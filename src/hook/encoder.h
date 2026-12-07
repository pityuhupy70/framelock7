// FrameLock hook DLL - JPEG encoder worker: bounded job queue, WIC encoding, durable commit, take finalization.
#pragma once
#include "hook_common.h"

struct Completion {
    std::mutex mx;
    std::condition_variable cv;
    bool done = false;
    bool success = false;
    HRESULT hr = S_OK;
    const wchar_t* stage = nullptr;   // all stage names are static string literals
};

// One frame (pixels already in CPU memory) or the end-of-take marker.
struct Job {
    int takeId = 0; int64_t idx = -1; std::wstring dir;
    int w = 0, h = 0; PF pf = PF::BGR24; size_t pitch = 0; std::vector<uint8_t> raw;
    bool limitedRange = false;
    std::shared_ptr<Completion> completion;
    bool end = false; int64_t endCount = 0; int64_t testTarget = 0; bool realtime = false; double wallSec = 0;
    int64_t fpsNum = 24, fpsDen = 1;
    int64_t boundaryReleases = 0, suspectReleases = 0; bool strictClock = false;
};

void Enqueue(Job&& j);                                              // blocks while the queue is full
bool EnqueueAndWait(Job&& j, const wchar_t*& stage, HRESULT& hr);  // returns after the JPEG is committed

void LoadTestFaultInjection();   // FRAMELOCK_TEST_* environment variables (CI runtime tests only)
bool StartEncoderWorker();
bool EncoderAvailable();
