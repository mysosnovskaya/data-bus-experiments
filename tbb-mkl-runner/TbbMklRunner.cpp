// ============================================================================
// TbbMklRunner — распараллеливание ВНУТРИ работы отдано oneMKL, oneTBB однопоточный.
//
// Программе передаётся только ЗАДАЧА: список работ и частичный порядок (DEPS).
// Секции ORDER/MODES игнорируются.
//
// Кто что делает:
//   1) МЕЖДУ работами — oneTBB flow graph (узел на работу, рёбра из DEPS), но в
//      ОДНОМ потоке: global_control(max_allowed_parallelism = 1) и арена на 1 слот,
//      которую занимает главный поток. Граф лишь соблюдает частичный порядок;
//      работы идут строго одна за другой, одновременно не исполняются никогда.
//   2) ВНУТРИ работы — сам oneMKL. Каждая из 100 итераций — ОДИН вызов MKL на
//      весь массив (vdErf(n, x, y), cblas_daxpy(n, ...) и т.д.), а на сколько
//      потоков его разрезать, решает многопоточный слой MKL. Никакого
//      parallel_for с нашей стороны нет.
//
// Почему слой MKL — OpenMP (libmkl_gnu_thread), а не TBB (libmkl_tbb_thread):
// TBB-слой MKL берёт потоки из арены вызывающего потока, а у нас TBB намеренно
// ограничен одним потоком — MKL тоже получил бы ровно один. OpenMP-слой от
// ограничений TBB не зависит. Переподписки нет: в каждый момент идёт только
// одна работа, значит и только одна OpenMP-команда.
//
// ПРИВЯЗКА К ЯДРАМ. Главный поток (он же мастер OpenMP-команды) — ядро 0.
// Остальные потоки MKL создаёт рантайм OpenMP; привязываются они стандартными
// переменными окружения, которые выставляет run.sh:
//     OMP_PLACES="{0},{1},{4},{5}"  OMP_PROC_BIND=close  OMP_NUM_THREADS=4
// Переменные читаются рантаймом ДО main, поэтому задать их из программы нельзя —
// без них программа отказывается запускаться (см. --no-checks).
// Перед серией идёт самопроверка: прогревочный вызов MKL, затем по /proc
// печатается каждый поток процесса, его привязка и потреблённое CPU-время.
// Если какой-то поток не прибит к одному из ядер {0,1,4,5} или два активных
// потока делят ядро — запуск прерывается, а не тратит часы на кривой замер.
//
// ЛОГИ: формат строк started/done совместим с tbb-parallel-runner. По каждой
// работе печатается фактический параллелизм (CPU-время процесса / время работы)
// и доля CPU-времени по ядрам (по потокам, прибитым к ядрам). В CPU-время входит
// и короткое spin-ожидание потоков OpenMP между вызовами — это нормально.
// ============================================================================

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <tbb/tbb.h>
#include <tbb/flow_graph.h>
#include <tbb/global_control.h>

#include "../common/JobsParallel.hpp"

// Сервисные функции MKL объявлены вручную, а не через mkl_service.h: в сборке без
// MKL_ILP64 JobsParallel.hpp переопределяет макросы mkl_malloc/mkl_free, и
// mkl_service.h с ними конфликтует. Сигнатуры совпадают с mkl_service.h.
extern "C" {
    int  MKL_Get_Max_Threads(void);
    int  MKL_Get_Dynamic(void);
    void MKL_Set_Dynamic(int flag);
    void MKL_Get_Version_String(char* buf, int len);
}

using namespace std;
using namespace std::chrono;
using namespace tbb::flow;
namespace fs = std::filesystem;

// --- топология: 4 счётных ядра одного сокета (пары {0,4} и {1,5} делят L2) ---
static const int N_CORES = 4;
static const int CORE_NUMBERS[N_CORES] = {0, 1, 4, 5};
static const int ITERATION_COUNT = 1;          // прогонов каждого примера

static long long nowMs() {
    return (long long) duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static void pinThisThreadTo(int physCore) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(physCore, &set);
    if (sched_setaffinity(0, sizeof(set), &set) < 0) {
        printf("!!! ПИННИНГ НЕ УДАЛСЯ: ядро %d, errno=%d (%s)\n", physCore, errno, strerror(errno));
    }
}

static int coreIndex(int core) {
    for (int i = 0; i < N_CORES; i++) if (CORE_NUMBERS[i] == core) return i;
    return -1;
}

// ---------------------------------------------------------------------------
// Снимок потоков процесса из /proc: CPU-время, последний CPU, привязка.
// Потоки MKL/OpenMP нам не принадлежат (pthread-хэндлов нет), поэтому смотрим
// на них снаружи, как это сделал бы top/ps.
// ---------------------------------------------------------------------------
struct ThreadInfo {
    long long cpuNs = 0;     // суммарное время на CPU
    int lastCpu = -1;        // на каком CPU поток был в последний раз
    int boundCore = -1;      // ядро, если маска ровно из одного CPU, иначе -1
    string affinity;         // маска списком CPU
};

static map<int, ThreadInfo> snapshotThreads() {
    static const long ticksPerSec = sysconf(_SC_CLK_TCK);
    map<int, ThreadInfo> result;
    error_code ec;
    for (const auto& entry : fs::directory_iterator("/proc/self/task", ec)) {
        int tid = atoi(entry.path().filename().string().c_str());
        if (tid <= 0) continue;
        ThreadInfo info;

        ifstream statFile(entry.path() / "stat");
        string line;
        if (!getline(statFile, line)) continue;              // поток успел завершиться
        size_t close = line.rfind(')');
        if (close == string::npos) continue;
        istringstream fields(line.substr(close + 2));
        vector<string> f;
        string token;
        while (fields >> token) f.push_back(token);
        // f[0] — поле 3 (state); utime = поле 14, stime = 15, processor = 39
        if (f.size() > 36) {
            info.lastCpu = atoi(f[36].c_str());
            info.cpuNs = (atoll(f[11].c_str()) + atoll(f[12].c_str())) * 1000000000LL / ticksPerSec;
        }
        // schedstat точнее (наносекунды), если ядро его отдаёт
        ifstream schedFile(entry.path() / "schedstat");
        long long ns = 0;
        if (schedFile >> ns && ns > 0) info.cpuNs = ns;

        cpu_set_t mask;
        CPU_ZERO(&mask);
        if (sched_getaffinity(tid, sizeof(mask), &mask) == 0) {
            int count = 0, single = -1;
            for (int c = 0; c < CPU_SETSIZE; c++) {
                if (!CPU_ISSET(c, &mask)) continue;
                if (!info.affinity.empty()) info.affinity += ",";
                info.affinity += to_string(c);
                count++;
                single = c;
            }
            if (count == 1) info.boundCore = single;
        }
        result[tid] = info;
    }
    return result;
}

static long long processCpuNs() {
    rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000000LL
         + (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1000LL;
}

// Какие библиотеки MKL / OpenMP / TBB реально загружены (по /proc/self/maps).
static set<string> loadedRuntimeLibs() {
    set<string> libs;
    ifstream maps("/proc/self/maps");
    string line;
    while (getline(maps, line)) {
        size_t slash = line.rfind('/');
        if (slash == string::npos) continue;
        string name = line.substr(slash + 1);
        if (name.rfind("libmkl_", 0) == 0 || name.rfind("libgomp", 0) == 0 ||
            name.rfind("libiomp", 0) == 0 || name.rfind("libtbb", 0) == 0) {
            libs.insert(name);
        }
    }
    return libs;
}

// ---------------------------------------------------------------------------
// Задача: работы и частичный порядок. Ничего больше.
// ---------------------------------------------------------------------------
struct Project {
    string name;
    vector<pair<string, int>> jobs;          // тип и размер
    vector<pair<int, int>> deps;             // ребро предшественник -> преемник
};

static Job* makeJob(const string& type, int size) {
    if (type == "ERF") return MklErfJob::create(size);
    if (type == "TGAMMA") return MklTgammaJob::create(size);
    if (type == "POW") return MklPowJob::create(size);
    if (type == "SQRTX") return MklSqrtJob::create(size);
    if (type == "COPY") return MklCopyJob::create(size);
    if (type == "SUM") return MklSumJob::create(size);
    if (type == "XPY") return MklXpyJob::create(size);
    if (type == "DOT") return MklDotJob::create(size);
    throw runtime_error("Неизвестный тип работы: " + type);
}

static Project parseProject(const string& path, const string& name) {
    ifstream in(path);
    if (!in) throw runtime_error("Не открывается файл: " + path);

    Project project;
    project.name = name;
    string tag;
    int count = 0;

    while (in >> tag) {
        if (tag == "JOBS") {
            in >> count;
            project.jobs.assign(count, {});
            for (int i = 0; i < count; i++) {
                int id, size;
                string type;
                in >> id >> type >> size;
                project.jobs[id] = {type, size};
            }
        } else if (tag == "DEPS") {
            in >> count;
            for (int i = 0; i < count; i++) {
                int from, to;
                in >> from >> to;
                project.deps.push_back({from, to});
            }
        } else {
            // секции ORDER/MODES игнорируем: порядок — граф, параллельность — MKL
            string rest;
            getline(in, rest);
        }
    }
    return project;
}

// ---------------------------------------------------------------------------
// Выполнение одной работы: 100 итераций, каждая — один вызов MKL на весь массив.
// executeRange(0, n, it) — ровно тот же вызов, что в tbb-parallel-runner делает
// каждый кусок parallel_for, только здесь диапазон целый и режет его MKL.
// ---------------------------------------------------------------------------
static void runJobMkl(const string& type, int size, int jobId) {
    printf("job %d_%s_%d started %lld\n", jobId, type.c_str(), size, nowMs());

    Job* job = makeJob(type, size);              // выделение и заполнение — однопоточно
    long scaledSize = job->getScaledSize();

    map<int, ThreadInfo> before = snapshotThreads();
    long long cpuBefore = processCpuNs();
    auto wallStart = steady_clock::now();

    for (int iteration = 0; iteration < Job::ITERATION_COUNT; iteration++) {
        job->executeRange(0, scaledSize, iteration);
    }

    double wallMs = duration<double, milli>(steady_clock::now() - wallStart).count();
    long long cpuAfter = processCpuNs();
    map<int, ThreadInfo> after = snapshotThreads();
    delete job;

    // CPU-время по ядрам: дельта каждого живого потока, отнесённая к его ядру
    long long byCore[N_CORES] = {0, 0, 0, 0};
    long long other = 0, total = 0;
    int threadsUsed = 0;
    for (const auto& [tid, info] : after) {
        auto it = before.find(tid);
        long long delta = info.cpuNs - (it != before.end() ? it->second.cpuNs : 0);
        if (delta <= 0) continue;
        total += delta;
        if (delta > wallMs * 1e6 * 0.01) threadsUsed++;     // >1% времени работы
        int idx = coreIndex(info.boundCore);
        if (idx >= 0) byCore[idx] += delta; else other += delta;
    }
    double parallelism = wallMs > 0 ? (double) (cpuAfter - cpuBefore) / 1e6 / wallMs : 1.0;

    printf("job %d_%s_%d done %lld | время %.0f ms | параллелизм %.2f | потоков %d | доли:",
           jobId, type.c_str(), size, nowMs(), wallMs, parallelism, threadsUsed);
    for (int i = 0; i < N_CORES; i++) {
        double share = total > 0 ? (double) byCore[i] / total * 100.0 : 0.0;
        printf(" слот%d(ядро%d)=%.0f%%", i, CORE_NUMBERS[i], share);
    }
    if (other > 0) {
        printf(" вне_счётных_ядер=%.0f%%  <<< ВНИМАНИЕ", (double) other / total * 100.0);
    }
    printf("\n");
}

// ---------------------------------------------------------------------------
// Граф работ: узел на работу, рёбра из DEPS. Исполняется в однопоточной арене
// главным потоком (arena.execute), поэтому работы идут строго последовательно.
// ---------------------------------------------------------------------------
static double runGraph(const Project& project, tbb::task_arena& arena) {
    int jobCount = (int) project.jobs.size();
    double elapsedMs = 0.0;

    arena.execute([&] {
        auto t0 = steady_clock::now();

        graph g;                                     // граф привязывается к этой арене
        broadcast_node<continue_msg> start(g);
        vector<continue_node<continue_msg>*> nodes(jobCount);

        for (int i = 0; i < jobCount; i++) {
            const string& type = project.jobs[i].first;
            int size = project.jobs[i].second;
            nodes[i] = new continue_node<continue_msg>(g, [type, size, i](const continue_msg&) {
                runJobMkl(type, size, i);
            });
        }

        vector<bool> hasPredecessor(jobCount, false);
        for (auto& edge : project.deps) {
            make_edge(*nodes[edge.first], *nodes[edge.second]);
            hasPredecessor[edge.second] = true;
        }
        for (int i = 0; i < jobCount; i++) {
            if (!hasPredecessor[i]) make_edge(start, *nodes[i]);
        }

        start.try_put(continue_msg());
        g.wait_for_all();

        elapsedMs = duration<double, milli>(steady_clock::now() - t0).count();
        for (int i = 0; i < jobCount; i++) delete nodes[i];
    });
    return elapsedMs;
}

// ---------------------------------------------------------------------------
// Самопроверка: прогревочный вызов MKL, затем таблица потоков процесса.
// Возвращает false, если привязка потоков нарушена.
// ---------------------------------------------------------------------------
static bool selfCheck() {
    const long n = 4000000;
    double* x = (double*) mkl_malloc(n * sizeof(double), 64);
    double* y = (double*) mkl_malloc(n * sizeof(double), 64);
    for (long i = 0; i < n; i++) { x[i] = (double) (i % 6000) * 0.001 - 3.0; y[i] = 0.0; }

    vdErf((int) n, x, y);                            // поднять потоки OpenMP заранее
    map<int, ThreadInfo> before = snapshotThreads();
    long long cpuBefore = processCpuNs();
    auto t0 = steady_clock::now();
    for (int i = 0; i < 30; i++) vdErf((int) n, x, y);
    double wallMs = duration<double, milli>(steady_clock::now() - t0).count();
    double parallelism = (double) (processCpuNs() - cpuBefore) / 1e6 / wallMs;
    map<int, ThreadInfo> after = snapshotThreads();
    mkl_free(x);
    mkl_free(y);

    printf("Самопроверка MKL: 30 x vdErf(%ld) за %.0f ms, параллелизм %.2f\n", n, wallMs, parallelism);
    bool ok = true;
    int active = 0;
    set<int> activeCores;
    for (const auto& [tid, info] : after) {
        auto it = before.find(tid);
        long long delta = info.cpuNs - (it != before.end() ? it->second.cpuNs : 0);
        bool isActive = delta > wallMs * 1e6 * 0.05;   // >5% времени прогрева
        string problem;
        if (coreIndex(info.boundCore) < 0) {
            problem = "не прибит к счётному ядру";
        } else if (isActive && activeCores.count(info.boundCore)) {
            problem = "ядро уже занято другим активным потоком";
        }
        if (isActive) { active++; activeCores.insert(info.boundCore); }
        printf("  поток %d: привязка=[%s] последний_CPU=%d CPU_за_прогрев=%.0f ms%s%s\n",
               tid, info.affinity.c_str(), info.lastCpu, delta / 1e6,
               isActive ? " (активен)" : "",
               problem.empty() ? "" : ("   <<< ОШИБКА: " + problem).c_str());
        if (!problem.empty()) ok = false;
    }
    printf("  => активных потоков: %d из %d%s\n", active, N_CORES,
           active < 2 ? "   <<< ВНИМАНИЕ: MKL не распараллеливает вызов" : "");
    return ok;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);            // построчно: лог виден через tail -f

    if (argc < 3) {
        cerr << "usage: " << argv[0] << " <папка_с_проектами> <файл_результатов> [--no-dynamic] [--no-checks]\n"
             << "  Запускать через run.sh: он выставляет OMP_PLACES/OMP_PROC_BIND.\n"
             << "  --no-dynamic: mkl_set_dynamic(0) — MKL обязан брать все потоки на каждый вызов\n"
             << "                (по умолчанию MKL сам решает, сколько потоков брать)\n"
             << "  --no-checks:  не прерывать запуск при ошибках окружения/привязки\n";
        return 1;
    }
    string projectsDir = argv[1];
    string outputPath = argv[2];
    bool noDynamic = false, noChecks = false;
    for (int a = 3; a < argc; a++) {
        string arg = argv[a];
        if (arg == "--no-dynamic") noDynamic = true;
        else if (arg == "--no-checks") noChecks = true;
        else { cerr << "Неизвестный аргумент: " << arg << "\n"; return 1; }
    }

    printf("BUILD: распараллеливание внутри работы — oneMKL (OpenMP), oneTBB однопоточный (%s %s)\n",
           __DATE__, __TIME__);

    // --- окружение OpenMP ---
    const char* envNames[] = {"OMP_NUM_THREADS", "MKL_NUM_THREADS", "OMP_PLACES", "OMP_PROC_BIND",
                              "MKL_DYNAMIC", "OMP_WAIT_POLICY", "KMP_AFFINITY", "GOMP_CPU_AFFINITY"};
    for (const char* name : envNames) {
        const char* value = getenv(name);
        printf("  %s=%s\n", name, value ? value : "(не задано)");
    }
    if (!getenv("OMP_PLACES") || !getenv("OMP_PROC_BIND")) {
        printf("!!! OMP_PLACES / OMP_PROC_BIND не заданы — потоки MKL не будут прибиты к ядрам. "
               "Запускайте через run.sh.\n");
        if (!noChecks) return 3;
    }

    // --- какой слой MKL загружен ---
    set<string> libs = loadedRuntimeLibs();
    printf("Загруженные библиотеки:");
    bool threadedLayer = false, sequentialLayer = false;
    for (const string& lib : libs) {
        printf(" %s", lib.c_str());
        if (lib.find("libmkl_gnu_thread") == 0 || lib.find("libmkl_intel_thread") == 0) threadedLayer = true;
        if (lib.find("libmkl_sequential") == 0) sequentialLayer = true;
    }
    printf("\n");
    if (!threadedLayer || sequentialLayer) {
        printf("!!! Не загружен многопоточный OpenMP-слой MKL (или загружен sequential) — "
               "MKL не будет параллелить. Проверьте compile-def.sh.\n");
        if (!noChecks) return 4;
    }

    // Главный поток — мастер OpenMP-команды: он считает наравне с потоками MKL,
    // поэтому сидит на счётном ядре 0 (первое место в OMP_PLACES).
    pinThisThreadTo(CORE_NUMBERS[0]);

    // oneTBB строго однопоточный: воркеров нет, арена на один слот под главный поток.
    tbb::global_control control(tbb::global_control::max_allowed_parallelism, 1);
    tbb::task_arena arena(1, 1);

    if (noDynamic) MKL_Set_Dynamic(0);
    char version[256] = {0};
    MKL_Get_Version_String(version, sizeof(version));
    printf("%s\n", version);
    printf("MKL: max_threads=%d dynamic=%d | TBB: max_allowed_parallelism=%zu, слотов арены=%d\n",
           MKL_Get_Max_Threads(), MKL_Get_Dynamic(),
           tbb::global_control::active_value(tbb::global_control::max_allowed_parallelism),
           arena.max_concurrency());

    if (!selfCheck()) {
        printf("!!! Привязка потоков нарушена — замер был бы некорректным.\n");
        if (!noChecks) return 5;
    }

    vector<string> names;
    for (const auto& entry : fs::directory_iterator(projectsDir)) {
        if (entry.path().extension() == ".txt") {
            names.push_back(entry.path().filename().string());
        }
    }
    sort(names.begin(), names.end());
    if (names.empty()) {
        cerr << "нет *.txt в " << projectsDir << "\n";
        return 2;
    }

    ofstream out(outputPath);
    out << "# project  avg_makespan_ms (oneMKL параллелит работу, oneTBB однопоточный, "
        << ITERATION_COUNT << " прогонов)\n";

    for (const string& name : names) {
        Project project = parseProject(projectsDir + "/" + name, name);
        cout << "=== Выполняется проект: " << name << " (" << project.jobs.size()
             << " работ, " << project.deps.size() << " зависимостей; работы по одной, параллелит MKL) ===" << endl;

        double sum = 0.0;
        for (int iteration = 0; iteration < ITERATION_COUNT; iteration++) {
            double ms = runGraph(project, arena);
            sum += ms;
            cout << "  итерация " << iteration << ": " << (long) ms << " ms" << endl;
        }
        long average = (long) (sum / ITERATION_COUNT);
        cout << "  среднее по " << ITERATION_COUNT << " итерациям: " << average << " ms" << endl;
        out << name << "  " << average << "\n";
        out.flush();
    }
    cout << "Готово. Результаты: " << outputPath << endl;
    return 0;
}
