// oot_host.cpp -- what the Xbox build's own files (xbox/src) gave Ship of Harkinian and libultraship, for the console: resources for the display lists,
// the clock, threads, where the saves are; and nothing where the console has nothing (the port's menu, the watchdog).
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <thread>

#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include "ship/Context.h"
#include "ship/resource/ResourceManager.h"
#include "ship/resource/archive/ArchiveManager.h"
#include "fast/resource/type/Texture.h"
#include "libultraship/libultra/controller.h"

extern "C" {
#include "arm.h"
}
#include "oot_host.h"

// ---------------------------------------------------------------- resources for the display lists (gfx_arm.c)
static bool Describe(const std::shared_ptr<Ship::IResource>& res, OotTex* t) {
    if (res == nullptr) return false;
    auto* tex = static_cast<Fast::Texture*>(res.get());
    if (tex->ImageData == nullptr) return false;
    t->data = tex->ImageData;
    t->size = tex->ImageDataSize;
    t->w = tex->Width;
    t->h = tex->Height;
    t->type = (uint8_t)tex->Type;
    t->raw = (tex->Flags & TEX_FLAG_LOAD_AS_RAW) != 0;
    t->hbyte = tex->HByteScale;
    t->vpix = tex->VPixelScale;
    return true;
}
extern "C" int oot_tex_named(const char* path, OotTex* t) {
    return Describe(Ship::Context::GetRawInstance()->GetResourceManager()->LoadResourceProcess(path), t);
}
extern "C" int oot_tex_hashed(uint64_t hash, OotTex* t) {
    auto rm = Ship::Context::GetRawInstance()->GetResourceManager();
    const char* name = rm->GetArchiveManager()->HashToCString(hash);
    return name != nullptr && Describe(rm->LoadResourceProcess(name), t);
}
extern "C" const void* oot_data_named(const char* path) {
    return Ship::Context::GetRawInstance()->GetResourceManager()->GetResourceRawPointer(path);
}
extern "C" const void* oot_data_hashed(uint64_t hash) {
    return Ship::Context::GetRawInstance()->GetResourceManager()->GetResourceRawPointer(hash);
}

// ---------------------------------------------------------------- the pads
extern "C" void oot_pads(OSContPad* pads) {
    OotPad p;
    arm_pad_read(&p);
    memset(pads, 0, sizeof(*pads) * MAXCONTROLLERS);
    pads[0].button = p.buttons;
    pads[0].stick_x = p.x;
    pads[0].stick_y = p.y;
    pads[0].right_stick_x = (s8)(p.rx * 80.0f);
    pads[0].right_stick_y = (s8)(p.ry * 80.0f);
}

// ---------------------------------------------------------------- the saves: save/Save/file1.sav..., written by a thread of their own
namespace {
struct Job {
    void (*run)(void*);
    void* arg;
};
std::mutex sJobMu;
std::condition_variable sJobCv;
std::deque<Job> sJobs;
bool sJobThread, sJobBusy;
void JobThread() {
    std::unique_lock<std::mutex> lock(sJobMu);
    for (;;) {
        sJobCv.wait(lock, [] { return !sJobs.empty(); });
        Job j = sJobs.front();
        sJobs.pop_front();
        sJobBusy = true;
        lock.unlock();
        j.run(j.arg);
        lock.lock();
        sJobBusy = false;
        sJobCv.notify_all();
    }
}
} // namespace
extern "C" {
void LusXbox_SaveRun(void (*run)(void*), void* arg) {
    std::lock_guard<std::mutex> lock(sJobMu);
    if (!sJobThread) {
        sJobThread = true;
        std::thread(JobThread).detach();
    }
    sJobs.push_back({ run, arg });
    sJobCv.notify_all();
}
void LusXbox_SaveWait(void) {
    std::unique_lock<std::mutex> lock(sJobMu);
    sJobCv.wait(lock, [] { return sJobs.empty() && !sJobBusy; });
}
void oot_flush_saves(void) {
    LusXbox_SaveWait();
}
int LusXbox_SlotPath(int slot, char* out, unsigned size) {
    snprintf(out, size, "save/Save/file%d.sav", slot + 1);
    return access(out, F_OK) == 0;
}
int LusXbox_SlotOpen(int slot, const char*, char* out, unsigned size) {
    LusXbox_SlotPath(slot, out, size);
    return 1;
}
void LusXbox_SlotName(int, const char*) {}
void LusXbox_SlotDelete(int) {}
void LusXbox_SaveSetUp(void) {
    mkdir("save", 0755);
    mkdir("save/Save", 0755);
}
void LusXbox_FlushDirOf(const char* file) { // the file is on the card before the game goes on to say so
    if (FILE* f = fopen(file, "rb")) {
        fsync(fileno(f));
        fclose(f);
    }
}

// ---------------------------------------------------------------- the clock, threads
double LusXbox_Seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
extern double gArmWaited; // arm_sys.c
extern double gGfxWaited; // gfx_arm.c: for the picture before the last to be drawn
double LusXbox_WaitSeconds(void) { return gArmWaited + gGfxWaited; }
unsigned LusXbox_ThreadId(void) { return (unsigned)(uintptr_t)pthread_self(); }
void LusXbox_Sleep(unsigned ms) { usleep(ms * 1000); }
static void* ThreadMain(void* entry) {
    arm_fpu_setup();
    ((void (*)(void))entry)();
    return nullptr;
}
void LusXbox_StartThread(void (*entry)(void), unsigned stackBytes) {
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stackBytes < 512 * 1024 ? 512 * 1024 : stackBytes);
    if (pthread_create(&th, &a, ThreadMain, (void*)entry) == 0) pthread_detach(th);
}
void LusXbox_RaiseThisThread(void) { // the sound's: it runs as soon as it may (root on the console)
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 10;
    if (pthread_setschedparam(pthread_self(), SCHED_RR, &sp) != 0) arm_log("audio: no real-time priority\n");
}
int LusXbox_Readable(const void* p, unsigned long) { return (uintptr_t)p >= 0x10000; }

// ---------------------------------------------------------------- the log's notes; nothing for what the console hasn't got
volatile int gLusxLogOn = 1;
double gLusxCyclesPerMs = 1000000.0; // (its clock counts nanoseconds)
uint64_t gLusxHeapCycles;
uint32_t gLusxHeapCalls;
void LusxLog_Send(const char* line) { arm_log("%s", line); }
void LusxLog_Settle(int) {}
void LusxLog_Apply(void) {}
void LusXbox_Step(const char* step) {
    static double start;
    const double now = LusXbox_Seconds();
    if (start == 0) start = now;
    arm_log("start: %5.0f ms: %s\n", (now - start) * 1000.0, step);
}
void LusXbox_LogMemory(const char* when) {
    char line[128];
    long kb = 0;
    if (FILE* f = fopen("/proc/self/statm", "r")) {
        long size, res;
        if (fgets(line, sizeof(line), f) && sscanf(line, "%ld %ld", &size, &res) == 2) kb = res * 4;
        fclose(f);
    }
    arm_log("%s: %ld KB in use\n", when, kb);
}
void LusXbox_Where(const char*) {}
void LusXbox_Presented(void) {}
int LusxMenu_Wanted(void) { return 0; }
int LusxMenu_IsOpen(void) { return 0; }
struct OpusDecState;
void aOPUSdecImpl(void*, uint16_t, uint16_t, struct OpusDecState**, int32_t, uint32_t) {} // (samples of mods: none here)
void aOPUSFree(struct OpusDecState*) {}
}
void LusxMenu_LogCheats(void) {}

static void Terminate() {
    if (std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& ex) { arm_log("uncaught exception: %s\n", ex.what()); } catch (...) {
            arm_log("uncaught exception\n");
        }
    } else {
        arm_log("std::terminate\n");
    }
    arm_log_flush();
    abort();
}
static const bool sTerminate = (std::set_terminate(Terminate), true);
