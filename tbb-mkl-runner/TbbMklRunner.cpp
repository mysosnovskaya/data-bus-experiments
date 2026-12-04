// ============================================================================
// TbbMklRunner — параллельность МЕЖДУ работами даёт oneTBB, ВНУТРИ работы — oneMKL,
// и оба работают на ОДНОМ планировщике TBB (MKL слинкован с libmkl_tbb_thread).
//
// Программе передаётся только ЗАДАЧА: список работ и частичный порядок (DEPS).
// Секции ORDER/MODES игнорируются — всё решают рантаймы.
//
// Это идиоматичный способ сочетать TBB-приложение с многопоточным MKL:
//   1) МЕЖДУ работами — flow graph (узел на работу, рёбра из DEPS) в арене на 4
//      счётных воркера. Готовые работы разных цепочек идут одновременно.
//   2) ВНУТРИ работы — каждая из 100 итераций это ОДИН вызов MKL на весь массив
//      (vdTGamma(n, x, y), cblas_dcopy(n, ...) и т.д.). TBB-слой MKL сам режет
//      вызов через tbb::parallel_for в ТЕКУЩЕЙ арене — то есть в нашей, теми же
//      4 воркерами. Свободный воркер забирает куски той работы, где они есть.
//      Переподписки нет: потоков всегда ровно 4, своих потоков MKL не создаёт.
//
// Отличие от tbb-parallel-runner: там вызов режем мы (parallel_for + executeRange
// по кускам), здесь нарезку и гранулярность выбирает MKL.
//
// ИЗОЛЯЦИЯ. Тело работы обёрнуто в this_task_arena::isolate. Без неё воркер,
// ждущий окончания своего вызова MKL, может «украсть» задачу ДРУГОГО узла графа
// (целую работу другой цепочки) и выполнить её прямо на своём стеке — тогда
// текущая работа не завершится, пока не кончится чужая. Изоляция запрещает
// ждущему потоку брать чужие задачи, но не мешает другим воркерам помогать ему.
//
// Привязка к ядрам — как в tbb-parallel-runner: наблюдатель арены сажает поток
// слота i на CORE_NUMBERS[i-1]; главный поток спит на future на ядре сокета 1.
//
// САМОПРОВЕРКА перед серией: для каждого типа работы — ускорение вызова MKL на
// 4 воркерах относительно одного потока (вложенная арена на 1 слот). Это сразу
// показывает, какие функции TBB-слой MKL параллелит и выигрывают ли они от этого.
// Затем по /proc печатаются потоки процесса и их привязка; если активный поток
// не прибит к счётному ядру или два активных потока делят ядро — запуск прерывается.
//
// ЛОГИ: строки started/done совместимы по началу с tbb-parallel-runner. Как MKL
// поделил ОДНУ работу, снаружи не видно (это чёрный ящик). Поэтому в done
// печатается: время, со сколькими работами она пересекалась, и занятость каждого
// ядра за это время — суммарно по всем работам, шедшим в этот интервал.
// ============================================================================

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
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
    void MKL_Get_Version_String(char* buf, int len);
}

using namespace std;
using namespace std::chrono;
using namespace tbb::flow;
namespace fs = std::filesystem;

// --- топология: 4 счётных ядра одного сокета (пары {0,4} и {1,5} делят L2) ---
static const int N_CORES = 4;
static const int CORE_NUMBERS[N_CORES] = {0, 1, 4, 5};
static const int ORCHESTRATOR_CORE = 6;        // главный поток, сокет 1, не считает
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
// Наблюдатель арены: поток, занявший слот i, садится на CORE_NUMBERS[i-1].
// Слот 0 зарезервирован под внешний поток (он в арену не входит).
// ---------------------------------------------------------------------------
class PinningObserver : public tbb::task_scheduler_observer {
public:
    explicit PinningObserver(tbb::task_arena& arena) : tbb::task_scheduler_observer(arena) {
        observe(true);
    }

    void on_scheduler_entry(bool) override {
        int slot = tbb::this_task_arena::current_thread_index();
        if (slot >= 1 && slot <= N_CORES) pinThisThreadTo(CORE_NUMBERS[slot - 1]);
    }
};

// ---------------------------------------------------------------------------
// Снимок потоков процесса из /proc: CPU-время, последний CPU, привязка.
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

// CPU-время каждого счётного ядра между двумя снимками (по потокам, прибитым к ядру).
static void cpuByCore(const map<int, ThreadInfo>& before, const map<int, ThreadInfo>& after,
                      long long byCore[N_CORES], long long& other) {
    for (int i = 0; i < N_CORES; i++) byCore[i] = 0;
    other = 0;
    for (const auto& [tid, info] : after) {
        auto it = before.find(tid);
        long long delta = info.cpuNs - (it != before.end() ? it->second.cpuNs : 0);
        if (delta <= 0) continue;
        int idx = coreIndex(info.boundCore);
        if (idx >= 0) byCore[idx] += delta;
        else if (info.boundCore != ORCHESTRATOR_CORE) other += delta;
    }
}

// Какие библиотеки MKL / TBB / OpenMP реально загружены (по /proc/self/maps).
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
            // секции ORDER/MODES игнорируем: здесь всё решают TBB и MKL
            string rest;
            getline(in, rest);
        }
    }
    return project;
}

// Счётчики для «со сколькими работами пересеклась»: работа X пересекается со
// всеми, кто стартовал до конца X и не закончился до начала X.
static atomic<int> g_started{0};
static atomic<int> g_finished{0};

// ---------------------------------------------------------------------------
// Выполнение одной работы: 100 итераций, каждая — один вызов MKL на весь массив.
// executeRange(0, n, it) — тот же вызов MKL, что в tbb-parallel-runner делает
// каждый кусок parallel_for, только диапазон целый и режет его сам MKL.
// ---------------------------------------------------------------------------
static void runJobMkl(const string& type, int size, int jobId) {
    printf("job %d_%s_%d started %lld\n", jobId, type.c_str(), size, nowMs());
    int finishedBeforeMe = g_finished.load();
    g_started++;

    Job* job = makeJob(type, size);              // выделение и заполнение — однопоточно
    long scaledSize = job->getScaledSize();

    map<int, ThreadInfo> before = snapshotThreads();
    auto wallStart = steady_clock::now();

    tbb::this_task_arena::isolate([&] {
        for (int iteration = 0; iteration < Job::ITERATION_COUNT; iteration++) {
            job->executeRange(0, scaledSize, iteration);
        }
    });

    double wallMs = duration<double, milli>(steady_clock::now() - wallStart).count();
    map<int, ThreadInfo> after = snapshotThreads();
    int overlaps = g_started.load() - finishedBeforeMe - 1;
    g_finished++;
    delete job;

    long long byCore[N_CORES];
    long long other;
    cpuByCore(before, after, byCore, other);

    printf("job %d_%s_%d done %lld | время %.0f ms | пересекалась с %d работами | занятость ядер (все работы вместе):",
           jobId, type.c_str(), size, nowMs(), wallMs, overlaps);
    for (int i = 0; i < N_CORES; i++) {
        double busy = wallMs > 0 ? (double) byCore[i] / 1e6 / wallMs * 100.0 : 0.0;
        printf(" слот%d(ядро%d)=%.0f%%", i, CORE_NUMBERS[i], busy);
    }
    if (other > 0) {
        printf(" вне_счётных_ядер=%.0f ms  <<< ВНИМАНИЕ", other / 1e6);
    }
    printf("\n");
}

// ---------------------------------------------------------------------------
// Граф работ: узел на работу, рёбра из DEPS. Порядок и одновременность выбирает
// планировщик — приоритетов и подсказок не задаётся.
// ---------------------------------------------------------------------------
static double runGraph(const Project& project, tbb::task_arena& arena) {
    int jobCount = (int) project.jobs.size();
    double elapsedMs = 0.0;
    g_started = 0;
    g_finished = 0;

    promise<void> done;
    future<void> finished = done.get_future();

    // Граф СТРОИТСЯ И ИСПОЛНЯЕТСЯ ВНУТРИ АРЕНЫ: объект graph привязывается к арене
    // создавшего его потока (см. tbb-parallel-runner).
    arena.enqueue([&] {
        auto t0 = steady_clock::now();

        graph g;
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
        done.set_value();
    });
    finished.wait();
    return elapsedMs;
}

// ---------------------------------------------------------------------------
// Самопроверка. Для каждого типа работы: 5 вызовов MKL в однопоточной вложенной
// арене и 5 вызовов в нашей арене на 4 воркера -> ускорение. Затем таблица потоков.
// Возвращает false, если привязка потоков нарушена.
// ---------------------------------------------------------------------------
static bool selfCheck(tbb::task_arena& arena) {
    struct CheckCase { const char* type; int size; };
    static const CheckCase cases[] = {
        {"ERF", 2}, {"TGAMMA", 12}, {"POW", 2}, {"SQRTX", 4},
        {"COPY", 8}, {"SUM", 8}, {"XPY", 8}, {"DOT", 8},
    };
    const int calls = 5;

    printf("Самопроверка: ускорение вызова MKL на %d воркерах относительно 1 потока (по %d вызовов)\n",
           N_CORES, calls);
    bool vmlParallel = true;
    map<int, ThreadInfo> before = snapshotThreads();
    auto checkStart = steady_clock::now();

    promise<void> done;
    future<void> finished = done.get_future();
    arena.enqueue([&] {
        for (const CheckCase& c : cases) {
            Job* job = makeJob(c.type, c.size);
            long n = job->getScaledSize();
            job->executeRange(0, n, 0);                          // прогрев

            double singleMs = 0.0;
            {
                tbb::task_arena single(1, 1);                    // MKL получит ровно 1 поток
                single.execute([&] {
                    auto t0 = steady_clock::now();
                    for (int i = 0; i < calls; i++) job->executeRange(0, n, i);
                    singleMs = duration<double, milli>(steady_clock::now() - t0).count();
                });
            }

            double arenaMs = 0.0;
            tbb::this_task_arena::isolate([&] {
                auto t0 = steady_clock::now();
                for (int i = 0; i < calls; i++) job->executeRange(0, n, i);
                arenaMs = duration<double, milli>(steady_clock::now() - t0).count();
            });

            double speedup = arenaMs > 0 ? singleMs / arenaMs : 0.0;
            bool isVml = string(c.type) == "ERF" || string(c.type) == "TGAMMA" ||
                         string(c.type) == "POW" || string(c.type) == "SQRTX";
            if (isVml && speedup < 1.5) vmlParallel = false;
            printf("  %-6s n=%-9ld 1 поток %7.0f ms | арена %7.0f ms | ускорение %.2f\n",
                   c.type, n, singleMs, arenaMs, speedup);
            delete job;
        }
        done.set_value();
    });
    finished.wait();

    double wallMs = duration<double, milli>(steady_clock::now() - checkStart).count();
    map<int, ThreadInfo> after = snapshotThreads();

    if (!vmlParallel) {
        printf("  <<< ВНИМАНИЕ: VML-функции почти не ускоряются — похоже, TBB-слой MKL их не параллелит\n");
    }

    printf("Потоки процесса:\n");
    bool ok = true;
    int active = 0;
    set<int> activeCores;
    for (const auto& [tid, info] : after) {
        auto it = before.find(tid);
        long long delta = info.cpuNs - (it != before.end() ? it->second.cpuNs : 0);
        bool isActive = delta > wallMs * 1e6 * 0.05;            // >5% времени самопроверки
        string problem;
        if (isActive && coreIndex(info.boundCore) < 0) {
            problem = "считает не на счётном ядре";
        } else if (isActive && activeCores.count(info.boundCore)) {
            problem = "ядро уже занято другим активным потоком";
        }
        if (isActive) { active++; activeCores.insert(info.boundCore); }
        printf("  поток %d: привязка=[%s] последний_CPU=%d CPU_за_проверку=%.0f ms%s%s\n",
               tid, info.affinity.c_str(), info.lastCpu, delta / 1e6,
               isActive ? " (активен)" : "",
               problem.empty() ? "" : ("   <<< ОШИБКА: " + problem).c_str());
        if (!problem.empty()) ok = false;
    }
    printf("  => активных потоков: %d из %d%s\n", active, N_CORES,
           active != N_CORES ? "   <<< ВНИМАНИЕ: ожидалось ровно 4" : "");
    return ok;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);            // построчно: лог виден через tail -f

    if (argc < 3) {
        cerr << "usage: " << argv[0] << " <папка_с_проектами> <файл_результатов> [--no-checks]\n"
             << "  Параллельность между работами — oneTBB, внутри работы — oneMKL (TBB-слой).\n"
             << "  --no-checks: не прерывать запуск при ошибках слоя MKL / привязки потоков\n";
        return 1;
    }
    string projectsDir = argv[1];
    string outputPath = argv[2];
    bool noChecks = false;
    for (int a = 3; a < argc; a++) {
        string arg = argv[a];
        if (arg == "--no-checks") noChecks = true;
        else { cerr << "Неизвестный аргумент: " << arg << "\n"; return 1; }
    }

    printf("BUILD: между работами — oneTBB flow graph, внутри работы — oneMKL (TBB-слой), общая арена (%s %s)\n",
           __DATE__, __TIME__);

    // --- какой слой MKL загружен ---
    set<string> libs = loadedRuntimeLibs();
    printf("Загруженные библиотеки:");
    bool tbbLayer = false, otherLayer = false;
    for (const string& lib : libs) {
        printf(" %s", lib.c_str());
        if (lib.find("libmkl_tbb_thread") == 0) tbbLayer = true;
        if (lib.find("libmkl_sequential") == 0 || lib.find("libmkl_gnu_thread") == 0 ||
            lib.find("libmkl_intel_thread") == 0) otherLayer = true;
    }
    printf("\n");
    if (!tbbLayer || otherLayer) {
        printf("!!! MKL собран не с TBB-слоем (libmkl_tbb_thread) — нарезка вызовов MKL не будет "
               "делить воркеры с графом. Проверьте compile-def.sh.\n");
        if (!noChecks) return 4;
    }

    // Счётные ядра + одно ядро сокета 1 под главный поток. Маска шире на одно ядро,
    // чтобы главный поток не отнимал счётное ядро, пока ждёт завершения графа.
    cpu_set_t processMask;
    CPU_ZERO(&processMask);
    for (int i = 0; i < N_CORES; i++) CPU_SET(CORE_NUMBERS[i], &processMask);
    CPU_SET(ORCHESTRATOR_CORE, &processMask);
    if (sched_setaffinity(0, sizeof(processMask), &processMask) < 0) {
        cerr << "Не удалось задать маску процесса\n";
    }
    pinThisThreadTo(ORCHESTRATOR_CORE);

    // Как в tbb-parallel-runner: N_CORES+1 слот (резервный слот под внешний поток
    // остаётся пустым), рабочих потоков получается ровно N_CORES.
    tbb::global_control control(tbb::global_control::max_allowed_parallelism, N_CORES + 2);
    tbb::task_arena arena(N_CORES + 1);
    PinningObserver observer(arena);

    char version[256] = {0};
    MKL_Get_Version_String(version, sizeof(version));
    printf("%s\n", version);
    printf("MKL: max_threads=%d | TBB: max_allowed_parallelism=%zu, слотов арены=%d\n",
           MKL_Get_Max_Threads(),
           tbb::global_control::active_value(tbb::global_control::max_allowed_parallelism),
           arena.max_concurrency());

    if (!selfCheck(arena)) {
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
    out << "# project  avg_makespan_ms (oneTBB между работами + oneMKL TBB-слой внутри, "
        << ITERATION_COUNT << " прогонов)\n";

    for (const string& name : names) {
        Project project = parseProject(projectsDir + "/" + name, name);
        cout << "=== Выполняется проект: " << name << " (" << project.jobs.size()
             << " работ, " << project.deps.size() << " зависимостей; между работами — TBB, внутри — MKL) ===" << endl;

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
