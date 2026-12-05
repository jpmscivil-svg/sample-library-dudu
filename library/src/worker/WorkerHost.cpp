#include "WorkerHost.h"
namespace sld::worker
{
static std::atomic<std::uint64_t> gPeakWorkerBytes { 0 };
void notePeak (std::uint64_t b) { auto cur = gPeakWorkerBytes.load(); while (b > cur && ! gPeakWorkerBytes.compare_exchange_weak (cur, b)) {} }
std::uint64_t peakWorkerBytes() { return gPeakWorkerBytes.load(); }
}
#include "WorkerMain.h"
#include "util/Platform.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <future>
#include <mutex>
#include <functional>
#include <deque>
#include <condition_variable>
#include <thread>
#include <vector>

#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <aclapi.h>
 #include <sddl.h>
#else
 #include <cerrno>
 #include <csignal>
 #include <cstdio>
 #include <fcntl.h>
 #include <sys/prctl.h>
 #include <poll.h>
 #include <sys/resource.h>
 #include <sys/wait.h>
 #include <unistd.h>
#endif

namespace sld::worker
{

const char* kindName (CallResult::Kind k)
{
    switch (k)
    {
        case CallResult::Ok: return "ok"; case CallResult::Error: return "error"; case CallResult::Crashed: return "crashed";
        case CallResult::Limit: return "limit"; case CallResult::Stalled: return "stalled"; case CallResult::Timeout: return "timeout";
        case CallResult::Protocol: return "protocol"; case CallResult::Unavailable: return "unavailable";
    }
    return "?";
}

#ifdef _WIN32
namespace
{
struct H { HANDLE h = nullptr; ~H() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle (h); } };
std::wstring quoteArg (const std::wstring& a)
{
    if (! a.empty() && a.find_first_of (L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\""; int bs = 0;
    for (wchar_t c : a)
    {
        if (c == L'\\') { ++bs; continue; }
        if (c == L'"') { q.append ((size_t) bs * 2 + 1, L'\\'); q += c; bs = 0; continue; }
        q.append ((size_t) bs, L'\\'); bs = 0; q += c;
    }
    q.append ((size_t) bs * 2, L'\\'); q += L'"';
    return q;
}
} // namespace

std::unique_ptr<Worker> Worker::spawn (const std::string& exe, const std::string& role, const WorkerLimits& lim, const std::string& scratch, std::string& error)
{
    std::unique_ptr<Worker> w (new Worker());
    w->role_ = role; w->lim_ = lim;
    // pipes: child ends inheritable, parent ends not
    SECURITY_ATTRIBUTES sa { sizeof sa, nullptr, TRUE };
    H inR, inW, outR, outW;
    if (! CreatePipe (&inR.h, &inW.h, &sa, 1 << 16) || ! CreatePipe (&outR.h, &outW.h, &sa, 1 << 16)) { error = "pipe_failed"; return nullptr; }
    SetHandleInformation (inW.h, HANDLE_FLAG_INHERIT, 0); SetHandleInformation (outR.h, HANDLE_FLAG_INHERIT, 0);

    // restricted token at Low integrity
    H tok, rtok;
    if (! OpenProcessToken (GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, &tok.h)) { error = "token_open_failed"; return nullptr; }
    if (! CreateRestrictedToken (tok.h, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &rtok.h)) { error = "restricted_token_failed"; return nullptr; }
    PSID low = nullptr;
    if (! ConvertStringSidToSidW (L"S-1-16-4096", &low)) { error = "low_sid_failed"; return nullptr; }
    TOKEN_MANDATORY_LABEL tml {}; tml.Label.Attributes = SE_GROUP_INTEGRITY; tml.Label.Sid = low;
    const BOOL lowOk = SetTokenInformation (rtok.h, TokenIntegrityLevel, &tml, (DWORD) (sizeof tml + GetLengthSid (low)));
    LocalFree (low);
    if (! lowOk) { error = "low_integrity_failed"; return nullptr; }

    // job: memory limit, kill on close, one process, no breakaway, UI restrictions
    w->job_ = CreateJobObjectW (nullptr, nullptr);
    if (! w->job_) { error = "job_failed"; return nullptr; }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_JOB_MEMORY | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS
                                          | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION | JOB_OBJECT_LIMIT_PRIORITY_CLASS;
    li.BasicLimitInformation.ActiveProcessLimit = 1;
    li.BasicLimitInformation.PriorityClass = role == "scan" ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
    li.JobMemoryLimit = (SIZE_T) lim.memoryBytes;
    if (! SetInformationJobObject ((HANDLE) w->job_, JobObjectExtendedLimitInformation, &li, sizeof li)) { error = "job_limits_failed"; return nullptr; }
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui { JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS
                                         | JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD
                                         | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD };
    SetInformationJobObject ((HANDLE) w->job_, JobObjectBasicUIRestrictions, &ui, sizeof ui);

    // only the two pipe ends are inherited
    SIZE_T attrSize = 0; InitializeProcThreadAttributeList (nullptr, 1, 0, &attrSize);
    std::vector<unsigned char> attrBuf (attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST> (attrBuf.data());
    if (! InitializeProcThreadAttributeList (attrs, 1, 0, &attrSize)) { error = "attr_init_failed"; return nullptr; }
    HANDLE inherit[2] = { inR.h, outW.h };
    if (! UpdateProcThreadAttribute (attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr))
    { DeleteProcThreadAttributeList (attrs); error = "attr_update_failed"; return nullptr; }
    STARTUPINFOEXW si {}; si.StartupInfo.cb = sizeof si; si.lpAttributeList = attrs;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES; si.StartupInfo.hStdInput = inR.h; si.StartupInfo.hStdOutput = outW.h; si.StartupInfo.hStdError = nullptr;

    const std::wstring wexe = plat::widen (exe);
    std::wstring cmd = quoteArg (wexe) + L" --worker " + quoteArg (plat::widen (role));
    if (! scratch.empty()) cmd += L" --scratch " + quoteArg (plat::widen (scratch));
    PROCESS_INFORMATION pi {};
    const BOOL ok = CreateProcessAsUserW (rtok.h, wexe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                          CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                                          nullptr, nullptr, &si.StartupInfo, &pi);
    const DWORD spawnErr = ok ? 0 : GetLastError();
    DeleteProcThreadAttributeList (attrs);
    if (! ok) { error = "spawn_failed:" + std::to_string (spawnErr); return nullptr; }
    if (! AssignProcessToJobObject ((HANDLE) w->job_, pi.hProcess))
    {
        TerminateProcess (pi.hProcess, 1); CloseHandle (pi.hThread); CloseHandle (pi.hProcess); error = "job_assign_failed"; return nullptr;
    }
    ResumeThread (pi.hThread); CloseHandle (pi.hThread);
    w->process_ = pi.hProcess; w->pid_ = (int) pi.dwProcessId;
    w->toChild_ = inW.h; inW.h = nullptr; w->fromChild_ = outR.h; outR.h = nullptr;
    w->reader_ = std::thread ([p = w.get()] { p->readerLoop(); });
    return w;
}

bool Worker::exited (int& code, bool& signalled)
{
    signalled = false;
    if (WaitForSingleObject ((HANDLE) process_, 0) != WAIT_OBJECT_0) return false;
    DWORD c = 0; GetExitCodeProcess ((HANDLE) process_, &c); code = (int) c; return true;
}

void Worker::kill()
{
    if (job_)
    {   // N20 R1-10: the worker's peak memory (job accounting) is recorded before the job ends
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li {};
        if (QueryInformationJobObject ((HANDLE) job_, JobObjectExtendedLimitInformation, &li, sizeof li, nullptr)) notePeak ((std::uint64_t) li.PeakProcessMemoryUsed);
        TerminateJobObject ((HANDLE) job_, 0xDEAD);
    }
    if (process_) WaitForSingleObject ((HANDLE) process_, 5000);
    dead_ = true;
}

std::uint64_t Worker::residentBytes() { return 0; }   // the Job Object enforces the limit on Windows

Worker::~Worker()
{
    kill();
    // N20 R19-04: the reader is joined BEFORE its pipe is closed (the child is dead, so the reader reaches the end of the
    // pipe and returns); closing first could let it read a handle value already reused elsewhere
    if (reader_.joinable()) reader_.join();
    if (toChild_) CloseHandle ((HANDLE) toChild_);
    if (fromChild_) CloseHandle ((HANDLE) fromChild_);
    if (process_) CloseHandle ((HANDLE) process_);
    if (job_) CloseHandle ((HANDLE) job_);
}
#else
namespace
{
// L0b WP6 finding W1: Linux PR_SET_PDEATHSIG fires when the THREAD that forked the child exits, not the process. Workers
// are leased from short-lived threads (the scanner's per-chunk threads), so every fork happens on ONE process-lifetime
// spawner thread: workers still die with the process, never with the thread that happened to need them first.
class Spawner
{
public:
    static Spawner& get() { static Spawner* s = new Spawner(); return *s; }   // never destroyed: lives as long as the process
    void run (const std::function<void()>& f)
    {
        std::promise<void> done; auto fut = done.get_future();
        { std::lock_guard<std::mutex> g (m_); q_.push_back ([&] { f(); done.set_value(); }); }
        cv_.notify_one();
        fut.wait();
    }
private:
    Spawner() { std::thread ([this] { loop(); }).detach(); }
    void loop()
    {
        for (;;)
        {
            std::function<void()> f;
            { std::unique_lock<std::mutex> l (m_); cv_.wait (l, [&] { return ! q_.empty(); }); f = std::move (q_.front()); q_.pop_front(); }
            f();
        }
    }
    std::mutex m_; std::condition_variable cv_; std::deque<std::function<void()>> q_;
};

} // namespace

std::unique_ptr<Worker> Worker::spawn (const std::string& exe, const std::string& role, const WorkerLimits& lim, const std::string& scratch, std::string& error)
{
    static const bool ignoredSigpipe = [] { ::signal (SIGPIPE, SIG_IGN); return true; }();   // a dead worker = write error, not a signal
    (void) ignoredSigpipe;
    std::unique_ptr<Worker> w (new Worker());
    w->role_ = role; w->lim_ = lim;
    int toChild[2], fromChild[2];
    if (pipe2 (toChild, O_CLOEXEC) != 0) { error = "pipe_failed"; return nullptr; }
    if (pipe2 (fromChild, O_CLOEXEC) != 0) { ::close (toChild[0]); ::close (toChild[1]); error = "pipe_failed"; return nullptr; }
    // N20: the spawn returns only once the child has EXEC'd. Before exec the child still carries a copy of this
    // process's memory; sampling it then would count the UI's memory against the worker's 512 MB limit (and a large UI
    // could get a valid file quarantined as "over limit"). The close-on-exec pipe reads EOF exactly when exec succeeds.
    int execPipe[2];
    if (pipe2 (execPipe, O_CLOEXEC) != 0) { for (int f : { toChild[0], toChild[1], fromChild[0], fromChild[1] }) ::close (f); error = "pipe_failed"; return nullptr; }
    std::vector<std::string> args { exe, "--worker", role };
    if (! scratch.empty()) { args.push_back ("--scratch"); args.push_back (scratch); }
    std::vector<char*> argv; for (auto& a : args) argv.push_back (a.data()); argv.push_back (nullptr);
    const pid_t parent = getpid();
    const bool lowerPriority = role == "scan";
    pid_t pid = -1;
    Spawner::get().run ([&] {
    pid = fork();
    if (pid == 0)
    {
        // child: async-signal-safe calls only
        const char failed = 1;   // N20 R3-10: every early exit that runs code says so on the exec pipe. EOF means exec
                                 // succeeded - or the child died by a signal before exec (R4-07): then its first call fails as
                                 // Crashed, and a crash is charged to a file only if it repeats in another worker
        prctl (PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) { ssize_t ig = ::write (execPipe[1], &failed, 1); (void) ig; _exit (70); }
        prctl (PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        if (lowerPriority) setpriority (PRIO_PROCESS, 0, 10);
        if (dup2 (toChild[0], 0) < 0 || dup2 (fromChild[1], 1) < 0) { ssize_t ig = ::write (execPipe[1], &failed, 1); (void) ig; _exit (71); }
        for (int fd = 3; fd < 1024; ++fd) if (fd != execPipe[1]) ::close (fd);   // only stdin/stdout (IPC), stderr and the exec pipe survive
        execv (exe.c_str(), argv.data());
        { ssize_t ignored = ::write (execPipe[1], &failed, 1); (void) ignored; }
        _exit (72);
    }
    ::close (execPipe[1]);
    });
    if (pid < 0) { for (int f : { toChild[0], toChild[1], fromChild[0], fromChild[1], execPipe[0] }) ::close (f); error = "fork_failed"; return nullptr; }
    {
        // N20 R3-10: bounded - a child stopped before exec must not hold the pool (the spawn runs under its mutex)
        char b = 0; ssize_t n = -1;
        pollfd pf { execPipe[0], POLLIN, 0 };
        int pr;
        do pr = ::poll (&pf, 1, 10000); while (pr < 0 && errno == EINTR);
        if (pr > 0) do n = ::read (execPipe[0], &b, 1); while (n < 0 && errno == EINTR);
        ::close (execPipe[0]);
        if (n != 0)
        {   // exec failed (or could not be confirmed): the child is reaped, nothing is used
            ::kill (pid, SIGKILL); int st = 0; waitpid (pid, &st, 0);
            for (int f : { toChild[0], toChild[1], fromChild[0], fromChild[1] }) ::close (f);
            error = "exec_failed"; return nullptr;
        }
    }
    ::close (toChild[0]); ::close (fromChild[1]);
    w->pid_ = pid; w->toChild_ = toChild[1]; w->fromChild_ = fromChild[0];
    w->reader_ = std::thread ([p = w.get()] { p->readerLoop(); });
    return w;
}

bool Worker::exited (int& code, bool& signalled)
{
    if (reaped_) { code = reapedCode_; signalled = reapedSignalled_; return true; }
    int st = 0;
    const pid_t r = waitpid (pid_, &st, WNOHANG);
    if (r != pid_) return false;
    reaped_ = true;
    if (WIFEXITED (st)) { reapedCode_ = WEXITSTATUS (st); reapedSignalled_ = false; }
    else { reapedCode_ = WIFSIGNALED (st) ? WTERMSIG (st) : -1; reapedSignalled_ = true; }
    code = reapedCode_; signalled = reapedSignalled_;
    return true;
}

void Worker::kill()
{
    if (! reaped_ && pid_ > 0)
    {   // N20 R1-10: the worker's own high-water mark (after exec), read before it ends
        char path[64]; std::snprintf (path, sizeof path, "/proc/%d/status", pid_);
        if (FILE* f = std::fopen (path, "r"))
        {
            char line[256];
            while (std::fgets (line, sizeof line, f)) { unsigned long kb = 0; if (std::sscanf (line, "VmHWM: %lu kB", &kb) == 1) { notePeak ((std::uint64_t) kb * 1024); break; } }
            std::fclose (f);
        }
        ::kill (pid_, SIGKILL);
        int st = 0; if (waitpid (pid_, &st, 0) == pid_) { reaped_ = true; reapedSignalled_ = true; reapedCode_ = SIGKILL; }
    }
    dead_ = true;
}

std::uint64_t Worker::residentBytes()
{
    char path[64]; std::snprintf (path, sizeof path, "/proc/%d/statm", pid_);
    FILE* f = std::fopen (path, "r"); if (! f) return 0;
    unsigned long long size = 0, rss = 0;
    const int n = std::fscanf (f, "%llu %llu", &size, &rss); std::fclose (f);
    return n == 2 ? rss * (std::uint64_t) sysconf (_SC_PAGESIZE) : 0;
}

Worker::~Worker()
{
    kill();
    // N20 R19-04: the reader is joined BEFORE its pipe is closed (the child is dead, so the reader reaches EOF and
    // returns); closing first let it read a descriptor number already reused by another thread
    if (reader_.joinable()) reader_.join();
    if (toChild_ > 0) ::close (toChild_);
    if (fromChild_ > 0) ::close (fromChild_);
}
#endif

void Worker::readerLoop()
{
    for (;;)
    {
        std::string f;
        const auto st = readFrame (fromChild_, f);
        std::lock_guard<std::mutex> l (m_);
        if (st != ReadStatus::Ok) { readerDone_ = true; readerStatus_ = st; cv_.notify_all(); return; }
        queuedBytes_ += f.size() + 64;
        if (queuedBytes_ > lim_.maxQueuedBytes)
        {   // the host stops reading: the worker is killed by the caller as a protocol violation
            queueOverflow_ = true; readerDone_ = true; frames_.clear(); queuedBytes_ = 0; cv_.notify_all(); return;
        }
        frames_.push_back (std::move (f));
        cv_.notify_all();
    }
}

bool Worker::alive()
{
    if (dead_) return false;
    int c; bool s;
    if (exited (c, s)) { dead_ = true; return false; }
    return true;
}

bool Worker::post (mj::Value request, std::int64_t& id)
{
    if (busy_ || ! alive()) return false;                        // one outstanding request per worker
    id = nextId_++;
    request.set ("id", mj::Value::integer (id));
    const auto text = mj::write (request);
    if (text.size() > (1u << 20)) return false;                  // requests stay far below the pipe buffer
    busy_ = true;
    // N09 SLD-G1a-006: the send is bounded too. A worker that stops reading would block a plain pipe write forever
    // once the pipe buffer is full; the write runs on a helper thread and, past the deadline, the worker is killed,
    // which breaks the pipe and releases the writer (SIGPIPE is ignored; the write fails with EPIPE / ERROR_NO_DATA).
    std::packaged_task<bool()> task ([h = toChild_, t = std::move (text)] { return writeFrame (h, t); });
    auto done = task.get_future();
    std::thread sender (std::move (task));
    if (done.wait_for (std::chrono::milliseconds (lim_.sendTimeoutMs)) != std::future_status::ready)
    {
        kill();
        sender.join();
        busy_ = false; sendTimedOut_ = true;
        return false;
    }
    sender.join();
    if (! done.get()) { busy_ = false; return false; }
    return true;
}

CallResult Worker::call (mj::Value request, int totalTimeoutMs, const std::atomic<bool>* cancel)
{
    std::int64_t id = 0;
    if (! post (std::move (request), id))
    {
        CallResult r;
        r.kind = busy_ ? CallResult::Unavailable : sendTimedOut_ ? CallResult::Timeout : alive() ? CallResult::Protocol : CallResult::Crashed;
        r.detail = busy_ ? "busy" : sendTimedOut_ ? "send_timeout" : "send_failed";
        return r;
    }
    return wait (id, totalTimeoutMs, false, cancel);
}

// N09 SLD-G1a-006: deadlines (stall, total, memory) are checked on EVERY iteration before any frame is handled, at
// most a bounded batch of frames is handled per iteration, stale/unknown frames never count as progress, progress
// counts only when it increases, the host-side queue is bounded in bytes, and the frame schema is strict.
CallResult Worker::wait (std::int64_t id, int totalTimeoutMs, bool returnOnFirstNonProgress, const std::atomic<bool>* cancel)
{
    struct Idle { std::atomic<bool>& b; ~Idle() { b = false; } } idle { busy_ };
    CallResult res;
    const auto start = plat::nowMs();
    auto lastProgress = start; std::int64_t lastBytes = -1;
    std::uint64_t stale = 0;
    auto fatal = [&] (CallResult::Kind k, std::string why)
    {
        kill();
        res.kind = k; res.detail = std::move (why);
        int c = 0; bool s = false; if (exited (c, s)) res.exitCode = c;
        return res;
    };
    for (;;)
    {
        const auto now = plat::nowMs();
        const auto rss = residentBytes(); notePeak (rss);
        if (rss > lim_.memoryBytes) return fatal (CallResult::Limit, "rss_over_limit:" + std::to_string (rss));
        if (lim_.stallMs > 0 && now - lastProgress > lim_.stallMs) return fatal (CallResult::Stalled, "no_progress_ms:" + std::to_string (now - lastProgress));
        if (totalTimeoutMs > 0 && now - start > totalTimeoutMs) return fatal (CallResult::Timeout, "total_ms:" + std::to_string (now - start));
        if (cancel && cancel->load()) return fatal (CallResult::Timeout, "cancelled");   // the only way to stop a running job

        std::deque<std::string> batch; bool done = false, overflow = false; ReadStatus rst = ReadStatus::Ok;
        {
            std::unique_lock<std::mutex> l (m_);
            cv_.wait_for (l, std::chrono::milliseconds (10), [&] { return ! frames_.empty() || readerDone_; });
            for (int k = 0; k < 64 && ! frames_.empty(); ++k)
            {
                queuedBytes_ -= std::min (queuedBytes_, frames_.front().size() + 64);
                batch.push_back (std::move (frames_.front())); frames_.pop_front();
            }
            if (batch.empty() && readerDone_) { done = true; rst = readerStatus_; overflow = queueOverflow_; }
        }
        for (auto& frame : batch)
        {
            mj::Value v; std::string err;
            if (! mj::parse (frame, v, err, 16) || v.type != mj::Type::Object) return fatal (CallResult::Protocol, "bad_json_frame");
            if (v.get ("id").type != mj::Type::Int) return fatal (CallResult::Protocol, "frame_without_id");
            const auto fid = v.get ("id").i;
            if (fid > id) return fatal (CallResult::Protocol, "frame_for_unknown_request");
            if (fid < id)
            {
                if (++stale > lim_.maxStaleFrames) return fatal (CallResult::Protocol, "stale_frame_flood");
                continue;                                          // late frame of an earlier, finished request
            }
            if (v.get ("progress").type == mj::Type::Int)
            {
                if (v.o.size() != 2 || v.get ("progress").i < 0) return fatal (CallResult::Protocol, "bad_progress_frame");
                if (v.get ("progress").i > lastBytes) { lastBytes = v.get ("progress").i; lastProgress = plat::nowMs(); }
            }
            else if (v.get ("ok").type == mj::Type::Bool)
            {
                if (v.get ("ok").b)
                {
                    if (v.o.size() != 3 || v.get ("result").type == mj::Type::Null) return fatal (CallResult::Protocol, "bad_result_frame");
                    res.kind = CallResult::Ok; res.result = v.get ("result");
                }
                else
                {
                    if (v.o.size() != 3 || v.get ("error").type != mj::Type::String) return fatal (CallResult::Protocol, "bad_error_frame");
                    res.kind = CallResult::Error; res.detail = v.get ("error").s;
                }
                return res;
            }
            else if (returnOnFirstNonProgress) { res.kind = CallResult::Ok; res.result = v; return res; }
            else return fatal (CallResult::Protocol, "unknown_frame");
        }
        if (done)
        {
            if (overflow) return fatal (CallResult::Protocol, "queue_over_budget");
            if (rst == ReadStatus::TooLarge) return fatal (CallResult::Protocol, "oversized_frame");
            // pipe closed: the worker exited; collect its exit code
            int code = 0; bool sig = false;
            for (int i = 0; i < 200 && ! exited (code, sig); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (10));
            dead_ = true;
            res.exitCode = code;
            if (! sig && code == kExitLimit) { res.kind = CallResult::Limit; res.detail = "worker_reported_memory_limit"; }
            else { res.kind = CallResult::Crashed; res.detail = std::string (sig ? "signal " : "exit ") + std::to_string (code); }
            return res;
        }
    }
}

WorkerPool::WorkerPool (std::string exe, const fs::SafeWriter* writer, std::string dataRootId, WorkerLimits lim, int maxWorkers)
    : exe_ (std::move (exe)), writer_ (writer), dataRoot_ (std::move (dataRootId)), lim_ (lim), max_ (std::clamp (maxWorkers, 1, kMaxWorkersTotal)) {}

WorkerPool::~WorkerPool()
{
    std::lock_guard<std::mutex> g (mu_);
    for (auto& s : workers_) { s.w.reset(); cleanup (s); }
}

void WorkerPool::cleanup (Slot& s)
{
    if (writer_ && ! s.scratchRel.empty()) writer_->removeOwnedTree (dataRoot_, s.scratchRel, s.scratchId, s.scratchToken);
    s.scratchRel.clear();
}

void WorkerPool::reapLocked()
{
    for (auto it = workers_.begin(); it != workers_.end();)
    {
        // N20 R2-05: only lease-made workers are reaped here; a get()-made worker may still be in its caller's hands
        // (the caller retires it, as Dispatcher and the exporter do on a failed call)
        if (it->viaLease && ! it->leased && ! it->w->alive()) { it->w.reset(); cleanup (*it); it = workers_.erase (it); }
        else ++it;
    }
}

int WorkerPool::liveCount()
{
    std::lock_guard<std::mutex> g (mu_);
    reapLocked();
    return (int) workers_.size();
}

std::string WorkerPool::scratchOf (const Worker* w) const
{
    std::lock_guard<std::mutex> g (mu_);
    for (auto& s : workers_) if (s.w.get() == w) return s.scratchAbs;
    return {};
}

Worker* WorkerPool::get (const std::string& role, std::string& error)
{
    std::lock_guard<std::mutex> g (mu_);
    reapLocked();
    for (auto it = workers_.begin(); it != workers_.end(); ++it)
    {
        auto& s = *it;
        if (s.w->role() == role && ! s.leased && ! s.viaLease)                  // N20 R1-04: the two populations never mix
        {
            if (s.w->busy()) { error = "worker_busy"; return nullptr; }
            if (! s.w->alive())
            {   // N20 R3-03: it died while idle (OOM killer, external kill): never hand it out (the next VALID file would be
                // quarantined as its crash). The object is parked, not freed: a caller may still hold its pointer.
                s.w->kill();                                                     // reaps the process (N20 R4-06)
                deadIdle_.push_back (std::move (s.w)); cleanup (s); workers_.erase (it);
                // N20 R5-05: never freed while the pool lives (R4-06's cap could free an object still in a caller's hands).
                // The process is gone (killed and reaped above); what stays per idle death is the object, its two pipe
                // handles and its finished reader thread - bounded by the number of idle worker deaths in a session.
                break;                                                           // a fresh one is made below
            }
            return s.w.get();
        }
    }
    if ((int) workers_.size() >= max_) { error = "worker_cap_reached"; return nullptr; }
    Slot slot;
    std::string scratchAbs;
    if (writer_)
    {
        slot.scratchRel = "scratch/" + role + "-" + std::to_string (plat::nowMs()) + "-" + std::to_string (++counter_);
        const auto d = writer_->makePrivateDir (dataRoot_, slot.scratchRel, true);
        if (! d.status.ok) { error = "scratch_refused: " + d.status.error + " " + d.status.detail; return nullptr; }
        slot.scratchId = d.identity; scratchAbs = d.absPath; slot.scratchAbs = d.absPath; slot.scratchToken = d.token;
    }
    slot.w = Worker::spawn (exe_, role, lim_, scratchAbs, error);
    if (! slot.w) { cleanup (slot); return nullptr; }
    slot.serial = ++serials_;
    workers_.push_back (std::move (slot));
    return workers_.back().w.get();
}

void WorkerPool::retire (Worker* w)
{
    std::lock_guard<std::mutex> g (mu_);
    for (auto it = workers_.begin(); it != workers_.end(); ++it)
        if (it->w.get() == w) { it->w->kill(); it->w.reset(); cleanup (*it); workers_.erase (it); break; }
    cv_.notify_all();
}

WorkerPool::Lease WorkerPool::lease (const std::string& role, std::string& error, int waitMs)
{
    std::unique_lock<std::mutex> g (mu_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds (std::max (0, waitMs));
    // L0b WP5: the audition role has priority (L-P4): while an audition lease waits, other roles do not take a worker,
    // and at the cap an IDLE lease-made worker of another role is retired to make room. The total cap never grows.
    const bool priority = role == "audition";
    struct Waiting { int& n; bool on; Waiting (int& c, bool p) : n (c), on (p) { if (on) ++n; } ~Waiting() { if (on) --n; } } waiting (priorityWaiting_, priority);
    for (;;)
    {
        reapLocked();
        const bool yield = ! priority && priorityWaiting_ > 0;
        // N20 R1-17: shortly after an audition, other roles never take (or evict for) the last free slot, so the next
        // audition is not stuck behind a long hash; the total cap never grows
        // N20 R2-06: the reserve never outlasts a waiter's own deadline (it may delay a scan, never make a file fail)
        const auto msLeft = std::chrono::duration_cast<std::chrono::milliseconds> (deadline - std::chrono::steady_clock::now()).count();
        const bool reserve = ! priority && auditionUsedAt_ >= 0 && plat::nowMs() - auditionUsedAt_ < 30000
                             && msLeft > 30000 - (plat::nowMs() - auditionUsedAt_);
        int othersInUse = 0; for (auto& s : workers_) othersInUse += s.w->role() != "audition" && (s.leased || ! s.viaLease);
        const bool capForOthers = reserve && othersInUse >= max_ - 1;
        if (priority) auditionUsedAt_ = plat::nowMs();
        if (! yield)
            for (auto& s : workers_)
                if (s.w->role() == role && s.viaLease && ! s.leased && ! s.w->busy() && s.w->alive() && ! (capForOthers && role != "audition"))
                {
                    s.leased = true;
                    Lease l; l.pool_ = this; l.w_ = s.w.get(); l.serial_ = s.serial; return l;
                }
        if (! yield && ! capForOthers && (int) workers_.size() >= max_)
            for (auto it = workers_.begin(); it != workers_.end(); ++it)
                if (it->viaLease && ! it->leased && it->w->role() != role && ! it->w->busy() && ! (reserve && it->w->role() == "audition"))
                {
                    it->w->kill(); it->w.reset(); cleanup (*it); workers_.erase (it);
                    break;
                }
        if (! yield && ! capForOthers && (int) workers_.size() < max_)
        {
            Slot slot;
            std::string scratchAbs;
            if (writer_)
            {
                slot.scratchRel = "scratch/" + role + "-" + std::to_string (plat::nowMs()) + "-" + std::to_string (++counter_);
                const auto d = writer_->makePrivateDir (dataRoot_, slot.scratchRel, true);
                if (! d.status.ok) { error = "scratch_refused: " + d.status.error + " " + d.status.detail; return {}; }
                slot.scratchId = d.identity; scratchAbs = d.absPath; slot.scratchAbs = d.absPath; slot.scratchToken = d.token;
            }
            slot.w = Worker::spawn (exe_, role, lim_, scratchAbs, error);
            if (! slot.w) { cleanup (slot); return {}; }
            slot.serial = ++serials_; slot.leased = true; slot.viaLease = true;
            workers_.push_back (std::move (slot));
            Lease l; l.pool_ = this; l.w_ = workers_.back().w.get(); l.serial_ = workers_.back().serial; return l;
        }
        // N20 R2-06: a waiter held back only by the audition reserve wakes when the reserve ends (it may then retire the
        // idle audition worker), instead of waiting out its whole deadline
        const auto reserveEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds (std::max<std::int64_t> (1, 30000 - (plat::nowMs() - auditionUsedAt_)));
        const auto until = capForOthers && reserveEnd < deadline ? reserveEnd : deadline;
        if (waitMs > 0 && until < deadline) { cv_.wait_until (g, until); continue; }
        if (waitMs <= 0 || cv_.wait_until (g, deadline) == std::cv_status::timeout)
        {
            error = "worker_cap_reached";
            if (priority) cv_.notify_all();          // yielding roles re-check once this priority waiter is gone
            return {};
        }
    }
}

void WorkerPool::release (Worker* w, bool retireIt)
{
    std::lock_guard<std::mutex> g (mu_);
    for (auto it = workers_.begin(); it != workers_.end(); ++it)
        if (it->w.get() == w)
        {
            if (retireIt) { it->w->kill(); it->w.reset(); cleanup (*it); workers_.erase (it); }
            else it->leased = false;
            break;
        }
    cv_.notify_all();
}

WorkerPool::Lease& WorkerPool::Lease::operator= (Lease&& o) noexcept
{
    if (this != &o)
    {
        if (pool_ && w_) pool_->release (w_, false);
        pool_ = o.pool_; w_ = o.w_; serial_ = o.serial_;
        o.pool_ = nullptr; o.w_ = nullptr; o.serial_ = 0;
    }
    return *this;
}
WorkerPool::Lease::~Lease() { if (pool_ && w_) pool_->release (w_, false); }
void WorkerPool::Lease::retire() { if (pool_ && w_) pool_->release (w_, true); w_ = nullptr; pool_ = nullptr; serial_ = 0; }
// tests only: start the process-wide spawner thread so a thread-leak baseline includes it
#ifdef _WIN32
void warmSpawnerForTests() {}                                    // no spawner thread on Windows (CreateProcess directly)
#else
void warmSpawnerForTests() { Spawner::get().run ([] {}); }
#endif
} // namespace sld::worker
