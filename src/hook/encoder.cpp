// FrameLock hook DLL - JPEG encoder worker.
//
// Every capture path reads its frame back SYNCHRONOUSLY inside the Present hook (GPU copy waited, pixels copied to
// RAM) before the clock may advance. Only JPEG encoding and the durable disk commit happen on this worker, through a
// bounded queue: the render thread waits instead of dropping frames. Waiting is harmless because the game clock is
// held at the step boundary meanwhile.
#include "encoder.h"
#include "runtime.h"
#include "take.h"
#include "virtual_clock.h"

// ============================================================ bounded encode queue
// v3: every API reads the frame back SYNCHRONOUSLY inside the Present hook (GPU copy waited, pixels copied to
// RAM) before the clock may advance. Only JPEG encoding + disk writes happen on the worker thread, through a
// bounded queue (backpressure: the render thread waits, frames are never dropped). Waiting is harmless: the
// game clock is held at the step boundary while we wait.
static const size_t kMaxJobs = 1;     // one bounded in-flight frame; the render thread waits for disk commit
static std::mutex g_jMx; static std::condition_variable g_jCv; static std::deque<Job> g_jobs;
static std::atomic<bool> g_workerStarted{ false };

void Enqueue(Job&& j) {
    std::unique_lock<std::mutex> l(g_jMx);
    if (!j.end && g_jobs.size() >= kMaxJobs) {
        const int64_t t0 = RealQPC();
        g_jCv.wait(l, [] { return g_jobs.size() < kMaxJobs; });
        Log(L"Backpressure: render thread waited %.1f ms for durable frame commit (frame %lld) - simulation timestamp held", RealMs(RealQPC() - t0), (long long)j.idx);
    }
    g_jobs.push_back(std::move(j));
    l.unlock(); g_jCv.notify_all();
}
static void CompleteJob(Job& j, bool success, HRESULT hr, const wchar_t* stage) {
    if (!j.completion) return;
    {
        std::lock_guard<std::mutex> l(j.completion->mx);
        j.completion->success = success;
        j.completion->hr = hr;
        j.completion->stage = stage;
        j.completion->done = true;
    }
    j.completion->cv.notify_one();
}
// The capture callback does not return until the JPEG has been committed and renamed.
// This is the hard boundary between captured frame n and simulation step n+1.
bool EnqueueAndWait(Job&& j, const wchar_t*& stage, HRESULT& hr) {
    if (!g_workerStarted.load(std::memory_order_acquire)) {
        stage = L"encoder worker thread unavailable"; hr = E_FAIL; return false;
    }
    std::shared_ptr<Completion> completion;
    try {
        completion = std::make_shared<Completion>();
        j.completion = completion;
        Enqueue(std::move(j));
    } catch (const std::bad_alloc&) {
        stage = L"encoder queue allocation (out of memory)"; hr = E_OUTOFMEMORY; return false;
    } catch (...) {
        stage = L"encoder queue exception"; hr = E_FAIL; return false;
    }
    std::unique_lock<std::mutex> l(completion->mx);
    completion->cv.wait(l, [&] { return completion->done; });
    stage = completion->stage ? completion->stage : L"JPEG worker";
    hr = completion->hr;
    return completion->success;
}

static bool EncodeJpeg(IWICImagingFactory* fac, const wchar_t* path, int w, int h, const uint8_t* data, bool v, HRESULT& hr, const wchar_t*& stage) {
    std::wstring tmp = std::wstring(path) + L".tmp";
    IWICStream* st = nullptr; IWICBitmapEncoder* enc = nullptr; IWICBitmapFrameEncode* fr = nullptr; IPropertyBag2* bag = nullptr;
    bool ok = false;
    do {
        stage = L"JPEG CreateStream";      hr = fac->CreateStream(&st); if (FAILED(hr)) break;
        stage = L"JPEG create file";       hr = st->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE); if (FAILED(hr)) break;
        stage = L"JPEG CreateEncoder";     hr = fac->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc); if (FAILED(hr)) break;
        stage = L"JPEG encoder Initialize"; hr = enc->Initialize(st, WICBitmapEncoderNoCache); if (FAILED(hr)) break;
        stage = L"JPEG CreateNewFrame";    hr = enc->CreateNewFrame(&fr, &bag); if (FAILED(hr)) break;
        HRESULT h1 = E_POINTER, h2 = E_POINTER;
        VARIANT var; VariantInit(&var);
        if (bag) {
            PROPBAG2 opt = {};
            opt.pstrName = (LPOLESTR)L"ImageQuality"; var.vt = VT_R4; var.fltVal = 1.0f; h1 = bag->Write(1, &opt, &var);
            opt.pstrName = (LPOLESTR)L"JpegYCrCbSubsampling"; var.vt = VT_UI1; var.bVal = (BYTE)WICJpegYCrCbSubsampling444; h2 = bag->Write(1, &opt, &var);
        }
        VariantClear(&var);
        if (!bag || FAILED(h1) || FAILED(h2)) {
            stage = L"JPEG quality 100% / 4:4:4 options";
            hr = !bag ? E_NOINTERFACE : (FAILED(h1) ? h1 : h2);
            Log(L"JPEG encoder does not support the required quality/chroma options (property bag %s, quality hr=0x%08X, 4:4:4 hr=0x%08X); refusing to commit a lower-quality frame",
                bag ? L"available" : L"unavailable", (unsigned)h1, (unsigned)h2);
            break;
        }
        stage = L"JPEG frame Initialize";  hr = fr->Initialize(bag); if (FAILED(hr)) break;
        stage = L"JPEG SetSize";           hr = fr->SetSize((UINT)w, (UINT)h); if (FAILED(hr)) break;
        stage = L"JPEG SetPixelFormat";
        WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR; hr = fr->SetPixelFormat(&pf); if (FAILED(hr)) break;
        if (pf != GUID_WICPixelFormat24bppBGR) { hr = WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT; break; }
        UINT stride = (UINT)w * 3;
        stage = L"JPEG WritePixels";       hr = fr->WritePixels((UINT)h, stride, stride * (UINT)h, (BYTE*)data); if (FAILED(hr)) break;
        stage = L"JPEG frame Commit";      hr = fr->Commit(); if (FAILED(hr)) break;
        stage = L"JPEG encoder Commit";    hr = enc->Commit(); if (FAILED(hr)) break;
        ok = true;
    } while (0);
    if (bag) bag->Release(); if (fr) fr->Release(); if (enc) enc->Release(); if (st) st->Release();   // closes the file
    if (ok) {
        stage = L"FlushFileBuffers .tmp";
        HANDLE fh = CreateFileW(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh == INVALID_HANDLE_VALUE) { hr = HRESULT_FROM_WIN32(GetLastError()); ok = false; }
        else {
            if (!FlushFileBuffers(fh)) { hr = HRESULT_FROM_WIN32(GetLastError()); ok = false; }
            CloseHandle(fh);
        }
    }
    if (ok) {
        stage = L"atomic rename .tmp -> .jpg (write-through)";
        if (!MoveFileExW(tmp.c_str(), path, MOVEFILE_WRITE_THROUGH)) { hr = HRESULT_FROM_WIN32(GetLastError()); ok = false; }
    }
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

// ---- review7: storage robustness. The game clock is held while the worker is in here, so waiting
// or retrying costs only wall time; it can never change which simulation state a frame shows.
// Fault injection (used by the CI runtime tests only; read once from the environment at init):
//   FRAMELOCK_TEST_FAIL_AT=<n>           frame n fails with a permanent write error
//   FRAMELOCK_TEST_TRANSIENT_FAILS=<k>   the first k write attempts of frame 1 fail with a sharing violation
//   FRAMELOCK_TEST_WRITE_DELAY_MS=<ms>   every frame write is delayed (slow-storage simulation)
static int64_t g_testFailAt = -1;
static int     g_testTransientFails = 0;
static DWORD   g_testWriteDelayMs = 0;
static int64_t EnvInt(const wchar_t* name, int64_t dflt) {
    wchar_t b[32] = {};
    const DWORD n = GetEnvironmentVariableW(name, b, 32);
    if (n == 0 || n >= 32) return dflt;
    wchar_t* e = nullptr; const long long v = wcstoll(b, &e, 10);
    return (e && e != b) ? (int64_t)v : dflt;
}
static bool IsTransientWriteError(HRESULT hr) {
    return hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) || hr == HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION) ||
           hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) || hr == HRESULT_FROM_WIN32(ERROR_NETWORK_BUSY) ||
           hr == HRESULT_FROM_WIN32(ERROR_UNEXP_NET_ERR) || hr == HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT) ||
           hr == HRESULT_FROM_WIN32(ERROR_USER_MAPPED_FILE) ||
           hr == STG_E_SHAREVIOLATION || hr == STG_E_LOCKVIOLATION || hr == STG_E_ACCESSDENIED;
}
static bool OutputDiskFull(const std::wstring& dir, HRESULT hr, uint64_t needBytes) {
    if (hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL) || hr == HRESULT_FROM_WIN32(ERROR_HANDLE_DISK_FULL) || hr == STG_E_MEDIUMFULL)
        return true;
    ULARGE_INTEGER freeBytes{};
    return GetDiskFreeSpaceExW(dir.c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart < needBytes + (64ull << 20);
}
// Encode + flush + atomic rename with bounded retries for transient errors (antivirus or indexer
// holding the .tmp, network share hiccup) and an indefinite, reported wait while the disk is full.
// Returns false only for a permanent error or when the user stops during a disk-full wait.
static bool EncodeJpeg(IWICImagingFactory* fac, const wchar_t* path, int w, int h, const uint8_t* data, bool v, HRESULT& hr, const wchar_t*& stage);
static bool CommitFrame(IWICImagingFactory* fac, const wchar_t* path, const std::wstring& dir, int64_t idx,
                        int w, int h, const uint8_t* data, bool v, HRESULT& hr, const wchar_t*& stage) {
    if (g_testWriteDelayMs) Sleep(g_testWriteDelayMs);
    if (idx == g_testFailAt) {
        stage = L"test-injected permanent write failure (FRAMELOCK_TEST_FAIL_AT)"; hr = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        return false;
    }
    const uint64_t need = (uint64_t)w * (uint64_t)h * 3u;
    unsigned transientTries = 0;
    for (;;) {
        bool ok;
        if (idx == 1 && g_testTransientFails > 0) {
            --g_testTransientFails;
            ok = false; stage = L"test-injected transient sharing violation"; hr = HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
        } else {
            ok = EncodeJpeg(fac, path, w, h, data, v, hr, stage);
        }
        if (ok) {
            if (transientTries) Log(L"frame %lld: write succeeded after %u retries", (long long)idx, transientTries);
            return true;
        }
        if (IsTransientWriteError(hr) && transientTries < 8) {
            const DWORD backoff = (DWORD)(std::min)(1000u, 25u << transientTries);
            ++transientTries;
            Log(L"frame %lld: transient write error at '%s' (0x%08X); retry %u/8 in %lu ms (game clock held)",
                (long long)idx, stage, (unsigned)hr, transientTries, backoff);
            Sleep(backoff);
            continue;
        }
        if (OutputDiskFull(dir, hr, need)) {
            wchar_t m[512];
            wchar_t kept[80];
            if (idx > 0) swprintf_s(kept, L"frames 0..%lld stay valid", (long long)idx - 1);
            else wcscpy_s(kept, L"no frame had been saved yet");
            swprintf_s(m, L"PAUSED: output disk is full while saving frame_%06lld (0x%08X). The game clock is held, no frame is lost. "
                L"Free disk space to continue automatically, or press F9 to stop (%s).",
                (long long)idx, (unsigned)hr, kept);
            SetStatus(m);
            for (;;) {
                Sleep(1000);
                if (g_sh && InterlockedCompareExchange(&g_sh->wantRecord, 0, 0) == 0) {
                    stage = L"output disk full (user stopped while waiting for free space)";
                    if (SUCCEEDED(hr)) hr = HRESULT_FROM_WIN32(ERROR_DISK_FULL);
                    return false;
                }
                ULARGE_INTEGER freeBytes{};
                if (GetDiskFreeSpaceExW(dir.c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart >= need + (256ull << 20)) break;
            }
            SetStatus(L"Disk space available again: resuming the take (game clock was held while waiting).");
            transientTries = 0;
            continue;
        }
        return false;   // permanent error: the caller stops the take and reports it
    }
}

static uint64_t Fnv1a(const uint8_t* p, size_t n) { uint64_t x = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { x ^= p[i]; x *= 1099511628211ull; } return x; }

// Self-test verification: file count, sequential names, sizes, decodability, repeated hashes.
static bool VerifyTake(IWICImagingFactory* fac, const std::wstring& dir, int64_t expect) {
    int64_t missing = 0, empty = 0, undecodable = 0, adjRepeat = 0, dupAny = 0, files = 0, tmpLeft = 0;
    std::unordered_set<uint64_t> seen; uint64_t prev = 0; std::vector<uint8_t> buf;
    for (int64_t i = 0; i < expect; i++) {
        wchar_t p[MAX_PATH + 32]; swprintf_s(p, L"%s\\frame_%06lld.jpg", dir.c_str(), (long long)i);
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (!GetFileAttributesExW(p, GetFileExInfoStandard, &fa)) { missing++; Log(L"TEST: missing %s", p); continue; }
        if (fa.nFileSizeLow == 0 && fa.nFileSizeHigh == 0) { empty++; Log(L"TEST: zero-size %s", p); continue; }
        IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fd = nullptr; IWICFormatConverter* cv = nullptr;
        HRESULT hr = fac ? fac->CreateDecoderFromFilename(p, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec) : E_POINTER;
        UINT w = 0, h = 0;
        if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &fd);
        if (SUCCEEDED(hr)) hr = fd->GetSize(&w, &h);
        if (SUCCEEDED(hr)) hr = fac->CreateFormatConverter(&cv);
        if (SUCCEEDED(hr)) hr = cv->Initialize(fd, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
        size_t verifyRow = 0, verifyBytes = 0;
        if (SUCCEEDED(hr) && !CalcBgrBytes((int)w, (int)h, verifyRow, verifyBytes)) hr = E_INVALIDARG;
        if (SUCCEEDED(hr)) { buf.resize(verifyBytes); hr = cv->CopyPixels(nullptr, (UINT)verifyRow, (UINT)buf.size(), buf.data()); }
        if (cv) cv->Release(); if (fd) fd->Release(); if (dec) dec->Release();
        if (FAILED(hr)) { undecodable++; Log(L"TEST: cannot decode %s hr=0x%08X", p, (unsigned)hr); continue; }
        uint64_t hs = Fnv1a(buf.data(), buf.size());
        if (i > 0 && hs == prev) { adjRepeat++; Log(L"TEST: frame_%06lld identical to previous frame", (long long)i); }
        if (!seen.insert(hs).second) dupAny++;
        prev = hs;
    }
    WIN32_FIND_DATAW fd; HANDLE fh = FindFirstFileW((dir + L"\\frame_*.jpg").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) { do files++; while (FindNextFileW(fh, &fd)); FindClose(fh); }
    fh = FindFirstFileW((dir + L"\\*.tmp").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) { do tmpLeft++; while (FindNextFileW(fh, &fd)); FindClose(fh); }
    bool filesOk = missing == 0 && empty == 0 && undecodable == 0 && files == expect && tmpLeft == 0;
    bool pass = filesOk;
    wchar_t m[512];
    swprintf_s(m, L"TEST %s: %lld/%lld files (frame_000000..frame_%06lld), missing %lld, zero-size %lld, undecodable %lld, leftover .tmp %lld, "
        L"repeated adjacent hashes %lld, duplicate hashes %lld%s",
        pass ? L"PASS" : L"FAIL", (long long)files, (long long)expect, (long long)expect - 1, (long long)missing, (long long)empty,
        (long long)undecodable, (long long)tmpLeft, (long long)adjRepeat, (long long)dupAny,
        (adjRepeat || dupAny) ? L" (WARNING: repeated pixel hashes; this can be a valid static/paused scene and is not proof of a dropped frame)" : L"");
    SetStatus(m);
    FILE* f = nullptr;
    if (_wfopen_s(&f, (dir + L"\\test_report.txt").c_str(), L"w, ccs=UTF-8") == 0 && f) { fwprintf(f, L"%s\n", m); fclose(f); }
    return pass;
}

// Writes take_info.txt + make_video.bat so the sequence is always encoded at exactly the recorded FPS
// (ffmpeg's image2 default is 25 fps - encoding a 60 fps take with the default would also look wrong).
static bool WriteTakeInfo(const Job& j) {
    FILE* f = nullptr;
    double fps = (double)j.fpsNum / (double)j.fpsDen;
    if (_wfopen_s(&f, (j.dir + L"\\take_info.txt").c_str(), L"w, ccs=UTF-8") != 0 || !f) return false;
    bool ok = true;
    if (f) {
        if (j.realtime)
            fwprintf(f, L"mode=REALTIME (not frame-locked)\nframes=%lld\nwall_seconds=%.3f\nmeasured_fps=%.3f\n"
                L"note=Real-time takes contain only the frames the game presented. They are NOT %.3f fps; use Locked mode for exact-speed export.\n",
                (long long)j.endCount, j.wallSec, j.wallSec > 0 ? j.endCount / j.wallSec : 0.0, fps);
        else
            fwprintf(f, L"mode=LOCKED (1 simulation step of exactly 1/FPS per captured frame)\nframes=%lld\nfps=%lld/%lld\nfps_decimal=%.6f\n"
                L"game_seconds=%.6f\nvideo_seconds_at_fps=%.6f\nfirst=frame_000000.jpg\nlast=frame_%06lld.jpg\n",
                (long long)j.endCount, (long long)j.fpsNum, (long long)j.fpsDen, fps,
                j.endCount / fps, j.endCount / fps, (long long)(j.endCount > 0 ? j.endCount - 1 : 0));
        if (!j.realtime)
            fwprintf(f, L"clock_policy=%s\nboundary_releases=%lld\nsuspect_releases=%lld\n"
                L"note=suspect_releases counts releases after which the game kept working before presenting; clock reads made after such a release in that step saw B(n+1). "
                L"Frame-start timestamps are unaffected. Use the Strict clock policy for a guarantee of 0.\n"
                L"note=boundary_releases counts steps in which the game polled its own clock (frame limiter / Sleep loop) longer than the adaptive hold; "
                L"clock reads after that point returned the next frame boundary exactly. 0 means every read in every step returned that step's own timestamp.\n",
                j.strictClock ? L"STRICT" : L"AUTO", (long long)j.boundaryReleases, (long long)j.suspectReleases);
        if (ferror(f) || fflush(f) != 0) ok = false;
        if (fclose(f) != 0) ok = false;
    }
    if (!ok) return false;
    if (j.endCount <= 0) return true;
    // Locked takes use the exact rational rate. Real-time takes use the measured average rate (approximate).
    wchar_t rate[64];
    if (j.realtime) {
        if (!(j.wallSec > 0)) return true;
        swprintf_s(rate, L"%.6f", (double)j.endCount / j.wallSec);
    } else {
        swprintf_s(rate, L"%lld/%lld", (long long)j.fpsNum, (long long)j.fpsDen);
    }
    const double seconds = j.realtime ? j.wallSec : j.endCount / fps;
    // Text mode: "\n" is written as CRLF (an explicit "\r\n" would become CR CR LF).
    if (_wfopen_s(&f, (j.dir + L"\\make_video.bat").c_str(), L"w") != 0 || !f) return false;
    {
        // The rate is set on the image-sequence input; no output -r, so FFmpeg never resamples the timestamps.
        // yuv420p needs even dimensions: the pad filter adds at most one black row/column to odd-sized frames.
        fwprintf(f, L"@echo off\n"
            L"cd /d \"%%~dp0\"\n"
            L"%s"
            L"where ffmpeg >nul 2>nul || (echo ffmpeg.exe was not found. Install FFmpeg and add it to PATH. & pause & exit /b 1)\n"
            L"ffmpeg -y -framerate %s -start_number 0 -i frame_%%06d.jpg -vf \"pad=ceil(iw/2)*2:ceil(ih/2)*2\" "
            L"-c:v libx264 -crf 12 -preset slow -pix_fmt yuv420p output.mp4\n"
            L"echo Expected duration: %.3f s (%lld frames at %s fps)\n"
            L"pause\n",
            j.realtime ? L"rem Real-time take: the rate below is the MEASURED average rate, not a locked rate.\n" : L"",
            rate, seconds, (long long)j.endCount, rate);
        if (ferror(f) || fflush(f) != 0) ok = false;
        if (fclose(f) != 0) ok = false;
    }
    return ok;
}

static DWORD WINAPI WorkerThread(LPVOID) {
    HRESULT hc = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* fac = nullptr;
    HRESULT hf = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    Log(L"Encoder thread: CoInitializeEx hr=0x%08X, WIC factory hr=0x%08X", (unsigned)hc, (unsigned)hf);
    std::vector<uint8_t> bgr;
    int savedTake = -1; int64_t savedCount = 0, savedNext = 0;   // review5: per-take integrity counters
    int takeW = 0, takeH = 0;                                     // review7: one resolution per take
    t_internal = true;
    for (;;) {
        Job j;
        { std::unique_lock<std::mutex> l(g_jMx); g_jCv.wait(l, [] { return !g_jobs.empty(); }); j = std::move(g_jobs.front()); g_jobs.pop_front(); }
        g_jCv.notify_all();
        try {
        if (j.end) {
            // review5: end-of-take integrity check. Frames are encoded strictly in order, so a complete locked take has
            // saved exactly endCount files with indices 0..endCount-1. Anything else is reported as an error instead of
            // a silent "Finished" (e.g. a frame that never reached the queue).
            int64_t saved = (savedTake == j.takeId) ? savedCount : 0;
            if (g_failedTake != j.takeId && saved != j.endCount) {
                wchar_t m[600];
                swprintf_s(m, L"ERROR: take integrity check failed: %lld frames captured but %lld saved in order. Do not use this take; see the log.",
                    (long long)j.endCount, (long long)saved);
                SetStatus(m);
                g_failedTake = j.takeId;
            }
            bool takeValid = g_failedTake != j.takeId;
            if (takeValid && j.testTarget > 0 && !VerifyTake(fac, j.dir, j.testTarget)) {
                g_failedTake = j.takeId;
                takeValid = false;
                SetStatus(L"ERROR: self-test verification failed. Do not use this take; inspect test_report.txt and FrameLock.log.");
            }
            if (takeValid) {
                if (!WriteTakeInfo(j)) {
                    SetStatus(L"Frames are committed and contiguous, but take_info.txt or make_video.bat could not be written. The image sequence is intact; encode it manually at the recorded FPS.");
                } else {
                    wchar_t m[800];
                    double fps = (double)j.fpsNum / (double)j.fpsDen;
                    if (j.realtime) swprintf_s(m, L"%sFinished (real-time, NOT frame-locked): %lld frames actually presented by the game in %.2f s (%.2f fps measured) -> %s",
                        j.testTarget > 0 ? L"TEST PASS. " : L"", (long long)j.endCount, j.wallSec,
                        j.wallSec > 0 ? j.endCount / j.wallSec : 0.0, j.dir.c_str());
                    else swprintf_s(m, L"%sFinished (locked, %s clock): %lld committed frames = %lld clock steps at %lld/%lld fps "
                        L"(%.6f fps; rendering took %.1f s real time; %lld limiter boundary releases). Encode with make_video.bat in %s",
                        j.testTarget > 0 ? L"TEST PASS. " : L"", j.strictClock ? L"strict" : L"auto", (long long)j.endCount, (long long)j.endCount,
                        (long long)j.fpsNum, (long long)j.fpsDen, fps, j.wallSec, (long long)j.boundaryReleases, j.dir.c_str());
                    SetStatus(m);
                }
            }
            // Published last, after the final status text, so observers (launcher, CI harness) see a complete result.
            if (g_sh) InterlockedExchange(&g_sh->takeResult, takeValid ? FL_RESULT_OK : FL_RESULT_FAILED);
            continue;
        }
        if (j.takeId == g_failedTake) {
            CompleteJob(j, false, E_FAIL, L"take already failed");
            continue;
        }
        if (savedTake != j.takeId) { savedTake = j.takeId; savedCount = 0; savedNext = 0; takeW = j.w; takeH = j.h; }
        if (j.w != takeW || j.h != takeH) {
            // An image sequence with mixed sizes cannot be encoded as one video at the recorded FPS.
            // Stop with a clear error instead of silently writing frames of another size.
            Log(L"ERROR: frame %lld is %dx%d but this take started at %dx%d (window/swapchain resized during recording)",
                (long long)j.idx, j.w, j.h, takeW, takeH);
            ReportAsyncFailure(j.takeId, j.idx, L"resolution changed during the take (resize/fullscreen toggle)", E_UNEXPECTED);
            CompleteJob(j, false, E_UNEXPECTED, L"resolution changed during the take (resize/fullscreen toggle)");
            continue;
        }
        if (j.idx != savedNext) {
            ReportAsyncFailure(j.takeId, savedNext, L"frame order check (expected index differs)", E_UNEXPECTED);
            CompleteJob(j, false, E_UNEXPECTED, L"frame order check");
            continue;
        }
        wchar_t path[MAX_PATH + 32]; swprintf_s(path, L"%s\\frame_%06lld.jpg", j.dir.c_str(), (long long)j.idx);
        bool v = j.idx < 2;
        const wchar_t* stage = L"WIC factory"; HRESULT e = hf; bool ok = false;
        if (fac) {
            const uint64_t outBytes = (j.w > 0 && j.h > 0) ? (uint64_t)j.w * (uint64_t)j.h * 3u : 0;
            size_t minPitch = 0, rawRequired = 0, outputRow = 0, outputBytes = 0;
            const bool rawLayoutOk = j.w > 0 && j.h > 0 && j.w <= 32768 && j.h <= 32768 &&
                (size_t)j.w <= (std::numeric_limits<size_t>::max)() / BppOf(j.pf) &&
                (minPitch = (size_t)j.w * BppOf(j.pf), j.pitch >= minPitch) &&
                (size_t)j.h <= (std::numeric_limits<size_t>::max)() / j.pitch &&
                (rawRequired = j.pitch * (size_t)j.h, j.raw.size() >= rawRequired);
            if (!rawLayoutOk || !CalcBgrBytes(j.w, j.h, outputRow, outputBytes) ||
                outBytes == 0 || outBytes != outputBytes || outBytes > (uint64_t)(std::numeric_limits<UINT>::max)()) {
                stage = L"frame dimensions / input pitch / buffer length"; e = E_INVALIDARG;
            } else {
                stage = L"pixel conversion";
                bgr.resize((size_t)outBytes);
                Convert(j.pf, j.raw.data(), j.pitch, j.w, j.h, bgr.data());
                if (j.limitedRange) ExpandLimitedRange(bgr.data(), bgr.size());
                if (v) Log(L"frame %lld: converted %dx%d (pf %d) -> BGR24", (long long)j.idx, j.w, j.h, (int)j.pf);
                ok = CommitFrame(fac, path, j.dir, j.idx, j.w, j.h, bgr.data(), v, e, stage);
            }
        }
        if (ok) {
            savedCount++; savedNext = j.idx + 1;
            if (g_sh) { InterlockedExchange64(&g_sh->framesSaved, j.idx + 1); g_sh->width = j.w; g_sh->height = j.h; }
            if (v || j.idx % 100 == 0) Log(L"Saved and flushed %s", path);
            CompleteJob(j, true, S_OK, L"saved");
        } else {
            Log(L"FAIL frame %lld path %s", (long long)j.idx, path);
            ReportAsyncFailure(j.takeId, j.idx, stage, e);
            CompleteJob(j, false, e, stage);
        }
        } catch (const std::bad_alloc&) {
            if (j.end) {
                g_failedTake = j.takeId;
                SetStatus(L"ERROR: out of memory while finalizing the take; treat this take as incomplete.");
            } else {
                ReportAsyncFailure(j.takeId, j.idx, L"encoder worker allocation", E_OUTOFMEMORY);
                CompleteJob(j, false, E_OUTOFMEMORY, L"encoder worker allocation");
            }
        } catch (...) {
            if (j.end) {
                g_failedTake = j.takeId;
                SetStatus(L"ERROR: exception while finalizing the take; treat this take as incomplete.");
            } else {
                ReportAsyncFailure(j.takeId, j.idx, L"encoder worker exception", E_FAIL);
                CompleteJob(j, false, E_FAIL, L"encoder worker exception");
            }
        }
    }
}

// ============================================================ lifecycle
void LoadTestFaultInjection() {
    g_testFailAt = EnvInt(L"FRAMELOCK_TEST_FAIL_AT", -1);
    g_testTransientFails = (int)EnvInt(L"FRAMELOCK_TEST_TRANSIENT_FAILS", 0);
    const int64_t delay = EnvInt(L"FRAMELOCK_TEST_WRITE_DELAY_MS", 0);
    g_testWriteDelayMs = delay > 0 && delay < 60000 ? (DWORD)delay : 0;
    if (g_testFailAt >= 0 || g_testTransientFails > 0 || g_testWriteDelayMs)
        Log(L"TEST FAULT INJECTION ACTIVE: fail_at=%lld transient_fails=%d write_delay_ms=%lu (CI runtime tests only)",
            (long long)g_testFailAt, g_testTransientFails, g_testWriteDelayMs);
}
bool StartEncoderWorker() {
    HANDLE worker = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
    if (!worker) { g_workerStarted.store(false, std::memory_order_release); return false; }
    CloseHandle(worker);
    g_workerStarted.store(true, std::memory_order_release);
    return true;
}
bool EncoderAvailable() { return g_workerStarted.load(std::memory_order_acquire); }
