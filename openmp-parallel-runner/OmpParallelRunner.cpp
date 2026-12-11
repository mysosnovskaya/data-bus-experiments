// ============================================================================
// OmpParallelRunner — ЕСТЕСТВЕННОЕ распараллеливание средствами OpenMP.
// Аналог tbb-parallel-runner: та же задача, тот же вывод, другой рантайм.
//
// На вход — только работы и частичный порядок (DEPS). Порядок выполнения,
// число ядер на работу и гранулярность снаружи не задаются: всё решает рантайм
// OpenMP (с g++ это libgomp). MKL однопоточный (libmkl_sequential).
//
// Два уровня параллелизма, оба на задачах OpenMP:
//   1) МЕЖДУ работами — задача (omp task) на работу. Работа порождается, когда
//      завершились все её предшественники: каждая работа по окончании уменьшает
//      счётчики незавершённых предшественников у своих преемников, и тот, кто
//      обнулил счётчик, порождает задачу преемника. Это эквивалент depend-графа,
//      но работает при любом числе предшественников и на любом g++ (depend с
//      переменным числом входов требует iterator из OpenMP 5.0).
//   2) ВНУТРИ работы — taskloop по ДИАПАЗОНУ ДАННЫХ на каждой из 100 итераций.
//      Массив делится на BLOCKS_PER_ITERATION блоков; сколько задач из них
//      сделать и какие потоки их выполнят, решает рантайм (taskloop без
//      grainsize/num_tasks).
//
// Чем это отличается от TBB по механике:
//   * libgomp держит ОБЩУЮ очередь задач команды под одной блокировкой, кражи
//     работы (work stealing) нет; TBB — локальные деки и кража.
//   * Задачи tied, поэтому поток, ждущий конца своего taskloop, по правилам
//     планирования OpenMP берёт только задачи-потомки своей работы. Это та же
//     изоляция, что в TBB даёт this_task_arena::isolate, только встроенная.
//
// Привязка к ядрам — как в TBB-раннерах: 4 потока команды на ядрах {0,1,4,5}
// одного сокета, поток с номером i на CORE_NUMBERS[i]. Главный поток — член
// команды (так устроен OpenMP), отдельного ядра-оркестратора нет.
// ============================================================================

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sched.h>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <omp.h>

#include "../common/JobsParallel.hpp"

// Служебные функции MKL объявлены вручную: mkl_service.h конфликтует с
// макросами mkl_malloc/mkl_free из JobsParallel.hpp.
extern "C" {
    int  MKL_Get_Max_Threads(void);
    void MKL_Get_Version_String(char* buf, int len);
}

using namespace std;
using namespace std::chrono;

// --- топология: 4 счётных ядра одного сокета ---
static const int N_CORES = 4;
static const int CORE_NUMBERS[N_CORES] = {0, 1, 4, 5};
static const int ITERATION_COUNT = 1;          // прогонов каждого примера
// На сколько блоков делится массив в каждой итерации работы. Это лишь
// пространство итераций taskloop; число задач выбирает рантайм.
static const long BLOCKS_PER_ITERATION = 64;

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

// Каждый поток команды садится на своё ядро. Вызывается в начале каждого
// parallel-региона: пул потоков libgomp переиспользуется, повторный вызов дешёвый.
static void pinTeamThread() {
    int tid = omp_get_thread_num();
    if (tid >= 0 && tid < N_CORES) pinThisThreadTo(CORE_NUMBERS[tid]);
}

// ---------------------------------------------------------------------------
// Учёт распараллеливания одной работы: кто сколько сделал.
// Индекс — номер потока в команде OpenMP, 0..N_CORES-1 (= ядро CORE_NUMBERS[i]).
// ---------------------------------------------------------------------------
struct ParallelismStats {
    atomic<long long> nanosByThread[N_CORES];
    atomic<long long> blocksByThread[N_CORES];

    ParallelismStats() {
        for (int i = 0; i < N_CORES; i++) {
            nanosByThread[i] = 0;
            blocksByThread[i] = 0;
        }
    }
};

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
            // секции ORDER/MODES игнорируем: здесь всё решает OpenMP
            string rest;
            getline(in, rest);
        }
    }
    return project;
}

// ---------------------------------------------------------------------------
// Выполнение одной работы. Массив выделяется один раз; каждая из 100 итераций —
// taskloop по блокам массива. Вызывается изнутри задачи OpenMP.
// ---------------------------------------------------------------------------
static void runJobOmp(const string& type, int size, int jobId) {
    printf("job %d_%s_%d started %lld\n", jobId, type.c_str(), size, nowMs());

    Job* job = makeJob(type, size);
    long scaledSize = job->getScaledSize();

    ParallelismStats stats;
    auto wallStart = steady_clock::now();

    for (int iteration = 0; iteration < Job::ITERATION_COUNT; iteration++) {
        // Ни grainsize, ни num_tasks не заданы: на сколько задач разбить блоки,
        // решает рантайм. В конце taskloop неявный taskgroup — итерация ждёт
        // все свои блоки, и ждущий поток сам выполняет блоки этой работы.
        #pragma omp taskloop firstprivate(job, scaledSize, iteration) shared(stats)
        for (long block = 0; block < BLOCKS_PER_ITERATION; block++) {
            long begin = scaledSize * block / BLOCKS_PER_ITERATION;
            long end = scaledSize * (block + 1) / BLOCKS_PER_ITERATION;
            int tid = omp_get_thread_num();
            if (tid < 0 || tid >= N_CORES) tid = 0;

            auto t0 = steady_clock::now();
            job->executeRange(begin, end, iteration);
            auto t1 = steady_clock::now();

            stats.nanosByThread[tid] += duration_cast<nanoseconds>(t1 - t0).count();
            stats.blocksByThread[tid] += 1;
        }
    }

    double wallMs = duration<double, milli>(steady_clock::now() - wallStart).count();
    delete job;

    long long totalNanos = 0;
    int threadsUsed = 0;
    for (int i = 0; i < N_CORES; i++) {
        totalNanos += stats.nanosByThread[i];
        if (stats.nanosByThread[i] > 0) threadsUsed++;
    }
    double parallelism = wallMs > 0 ? (double) totalNanos / 1e6 / wallMs : 1.0;

    // Формат как у tbb-parallel-runner, чтобы логи сравнивались одним парсером.
    printf("job %d_%s_%d done %lld | время %.0f ms | параллелизм %.2f | потоков %d | блоков %ld | доли:",
           jobId, type.c_str(), size, nowMs(), wallMs, parallelism, threadsUsed,
           BLOCKS_PER_ITERATION * (long) Job::ITERATION_COUNT);
    for (int i = 0; i < N_CORES; i++) {
        double share = totalNanos > 0 ? (double) stats.nanosByThread[i] / totalNanos * 100.0 : 0.0;
        printf(" поток%d(ядро%d)=%.0f%%", i, CORE_NUMBERS[i], share);
    }
    printf("\n");
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// Граф работ на задачах OpenMP. Работа порождается, когда завершился её
// последний предшественник. Порядок среди готовых работ выбирает рантайм.
// ---------------------------------------------------------------------------
struct GraphState {
    const Project* project;
    vector<vector<int>> successors;
    unique_ptr<atomic<int>[]> pendingPredecessors;
};

static void spawnJob(GraphState* state, int jobId) {
    #pragma omp task firstprivate(state, jobId)
    {
        const auto& job = state->project->jobs[jobId];
        runJobOmp(job.first, job.second, jobId);
        for (int next : state->successors[jobId]) {
            if (--state->pendingPredecessors[next] == 0) spawnJob(state, next);
        }
    }
}

static double runGraph(const Project& project) {
    int jobCount = (int) project.jobs.size();

    GraphState state;
    state.project = &project;
    state.successors.assign(jobCount, {});
    state.pendingPredecessors.reset(new atomic<int>[jobCount]);
    for (int i = 0; i < jobCount; i++) state.pendingPredecessors[i] = 0;
    for (auto& edge : project.deps) {
        state.successors[edge.first].push_back(edge.second);
        state.pendingPredecessors[edge.second]++;
    }
    GraphState* statePtr = &state;

    auto t0 = steady_clock::now();
    #pragma omp parallel num_threads(N_CORES) firstprivate(statePtr, jobCount)
    {
        pinTeamThread();
        // Один поток порождает работы без предшественников; остальные сразу
        // идут на неявный барьер в конце single и там берут задачи из очереди.
        #pragma omp single
        {
            for (int i = 0; i < jobCount; i++) {
                if (statePtr->pendingPredecessors[i] == 0) spawnJob(statePtr, i);
            }
        }
    }   // неявный барьер: регион завершается, когда выполнены все задачи
    return duration<double, milli>(steady_clock::now() - t0).count();
}

// ---------------------------------------------------------------------------
// Самопроверки: правильный MKL, 4 потока на 4 разных счётных ядрах.
// ---------------------------------------------------------------------------
static set<string> loadedRuntimeLibs() {
    set<string> libs;
    ifstream maps("/proc/self/maps");
    string line;
    while (getline(maps, line)) {
        size_t slash = line.rfind('/');
        if (slash == string::npos) continue;
        string name = line.substr(slash + 1);
        if (name.rfind("libmkl_", 0) == 0 || name.rfind("libgomp", 0) == 0 ||
            name.rfind("libiomp", 0) == 0 || name.rfind("libomp", 0) == 0 ||
            name.rfind("libtbb", 0) == 0) {
            libs.insert(name);
        }
    }
    return libs;
}

static int selfCheck() {
    char version[256] = {0};
    MKL_Get_Version_String(version, sizeof(version));
    printf("%s\n", version);
    printf("OpenMP: _OPENMP=%d, omp_get_max_threads()=%d | MKL: max_threads=%d\n",
           _OPENMP, omp_get_max_threads(), MKL_Get_Max_Threads());

    set<string> libs = loadedRuntimeLibs();
    printf("Загруженные библиотеки:");
    bool sequential = false, threadedMkl = false;
    for (const string& lib : libs) {
        printf(" %s", lib.c_str());
        if (lib.rfind("libmkl_sequential", 0) == 0) sequential = true;
        if (lib.find("_thread") != string::npos) threadedMkl = true;
    }
    printf("\n");
    if (!sequential || threadedMkl) {
        printf("!!! ОШИБКА: MKL должен быть однопоточным (libmkl_sequential, без *_thread)\n");
        return 4;
    }

    // Кто где реально работает: каждый поток команды сообщает своё ядро,
    // плюс короткий taskloop показывает, что задачи разбирают все потоки.
    int cpuOfThread[N_CORES];
    atomic<int> blocksOfThread[N_CORES];
    for (int i = 0; i < N_CORES; i++) { cpuOfThread[i] = -1; blocksOfThread[i] = 0; }
    int teamSize = 0;

    #pragma omp parallel num_threads(N_CORES) shared(cpuOfThread, blocksOfThread, teamSize)
    {
        pinTeamThread();
        int tid = omp_get_thread_num();
        if (tid < N_CORES) cpuOfThread[tid] = sched_getcpu();
        #pragma omp single
        {
            teamSize = omp_get_num_threads();
            #pragma omp taskloop shared(blocksOfThread)
            for (int k = 0; k < 4 * 1000; k++) {
                int t = omp_get_thread_num();
                if (t >= 0 && t < N_CORES) blocksOfThread[t]++;
                volatile double sink = 0.0;
                for (int j = 0; j < 20000; j++) sink += j * 0.5;
            }
        }
    }

    int active = 0;
    bool pinningOk = true;
    printf("Самопроверка: потоков в команде %d; поток->ядро и задач taskloop на поток:", teamSize);
    for (int i = 0; i < N_CORES; i++) {
        printf(" поток%d->ядро%d(%d)", i, cpuOfThread[i], blocksOfThread[i].load());
        if (blocksOfThread[i] > 0) active++;
        if (cpuOfThread[i] != CORE_NUMBERS[i]) pinningOk = false;
    }
    printf("  => работало потоков: %d из %d%s%s\n", active, N_CORES,
           active < N_CORES ? "   <<< ВНИМАНИЕ: параллельности нет" : "",
           pinningOk ? "" : "   <<< ВНИМАНИЕ: потоки не на своих ядрах");
    if (teamSize != N_CORES) {
        printf("!!! ОШИБКА: команда из %d потоков вместо %d\n", teamSize, N_CORES);
        return 5;
    }
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc < 3) {
        cerr << "usage: " << argv[0] << " <папка_с_проектами> <файл_результатов>\n"
             << "  На вход идут только работы и частичный порядок; как их\n"
             << "  распараллелить, полностью решает OpenMP. MKL однопоточный.\n";
        return 1;
    }
    string projectsDir = argv[1];
    string outputPath = argv[2];

    // Маска процесса — только счётные ядра: потоки пула OpenMP при создании
    // наследуют её, а затем садятся каждый на своё ядро.
    cpu_set_t processMask;
    CPU_ZERO(&processMask);
    for (int i = 0; i < N_CORES; i++) CPU_SET(CORE_NUMBERS[i], &processMask);
    if (sched_setaffinity(0, sizeof(processMask), &processMask) < 0) {
        cerr << "Не удалось задать маску процесса\n";
    }
    // Без явных клауз taskloop libgomp выбирает число задач по ICV nthreads;
    // фиксируем его равным числу счётных ядер.
    omp_set_num_threads(N_CORES);
    omp_set_dynamic(0);

    printf("BUILD: естественное распараллеливание OpenMP (task на работу, taskloop по данным), MKL sequential\n");
    int checkStatus = selfCheck();
    if (checkStatus != 0) return checkStatus;

    vector<string> names;
    for (const auto& entry : std::filesystem::directory_iterator(projectsDir)) {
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
    out << "# project  avg_makespan_ms (естественный OpenMP, " << ITERATION_COUNT << " прогонов)\n";

    for (const string& name : names) {
        Project project = parseProject(projectsDir + "/" + name, name);
        cout << "=== Выполняется проект: " << name << " (" << project.jobs.size()
             << " работ, " << project.deps.size() << " зависимостей; распараллеливание выбирает OpenMP) ===" << endl;

        double sum = 0.0;
        for (int iteration = 0; iteration < ITERATION_COUNT; iteration++) {
            double ms = runGraph(project);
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
