#include "AgentProcess.h"

#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace t3k::ui {

namespace {
constexpr size_t kErrTailBytes = 8 * 1024;
// A single ACP message can carry a whole tool result; refuse a runaway line
// rather than grow without bound.
constexpr size_t kMaxLineBytes = 32 * 1024 * 1024;
}  // namespace

// Everything a reader thread touches, shared with it so the threads can be
// detached: stopping never blocks the message thread on a pipe some
// grandchild still holds open.
struct AgentProcess::Impl {
  struct Shared {
    std::atomic<bool> live{true};
    std::mutex errMutex;
    std::string errTail;
  };
  std::shared_ptr<Shared> shared = std::make_shared<Shared>();
  std::mutex writeMutex;
  bool started = false;
#if JUCE_WINDOWS
  HANDLE process = nullptr;
  HANDLE job = nullptr;
  HANDLE in = nullptr;
#else
  pid_t pid = -1;
  int in = -1;
#endif
};

namespace {

// Splits a byte stream into lines and posts each one to the message thread.
class LineSplitter {
public:
  LineSplitter(std::shared_ptr<AgentProcess::Impl::Shared> shared, std::shared_ptr<std::atomic<bool>> owner,
               std::function<void(const juce::String&)>* target)
      : shared_(std::move(shared)), owner_(std::move(owner)), target_(target) {}

  void feed(const char* data, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      if (data[i] == '\n') {
        flush();
      } else if (pending_.size() < kMaxLineBytes) {
        pending_.push_back(data[i]);
      }
    }
  }
  void flush() {
    if (!pending_.empty() && pending_.back() == '\r') pending_.pop_back();
    if (pending_.empty()) return;
    auto line = juce::String::fromUTF8(pending_.data(), static_cast<int>(pending_.size()));
    pending_.clear();
    juce::MessageManager::callAsync([shared = shared_, owner = owner_, target = target_, line] {
      if (owner->load() && shared->live.load() && *target) (*target)(line);
    });
  }

private:
  std::shared_ptr<AgentProcess::Impl::Shared> shared_;
  std::shared_ptr<std::atomic<bool>> owner_;
  std::function<void(const juce::String&)>* target_;
  std::string pending_;
};

void keepTail(AgentProcess::Impl::Shared& shared, const char* data, size_t n) {
  std::lock_guard<std::mutex> lock(shared.errMutex);
  shared.errTail.append(data, n);
  if (shared.errTail.size() > kErrTailBytes) shared.errTail.erase(0, shared.errTail.size() - kErrTailBytes);
}

void postExit(const std::shared_ptr<AgentProcess::Impl::Shared>& shared, const std::shared_ptr<std::atomic<bool>>& owner,
              std::function<void()>* target) {
  juce::MessageManager::callAsync([shared, owner, target] {
    if (owner->load() && shared->live.load() && *target) (*target)();
  });
}

}  // namespace

AgentProcess::AgentProcess() : impl_(std::make_unique<Impl>()) {}

AgentProcess::~AgentProcess() {
  alive_->store(false);
  stop();
}

juce::String AgentProcess::errorTail() const {
  std::lock_guard<std::mutex> lock(impl_->shared->errMutex);
  return juce::String::fromUTF8(impl_->shared->errTail.data(), static_cast<int>(impl_->shared->errTail.size())).trim();
}

#if JUCE_WINDOWS

namespace {

// CommandLineToArgvW's rules, inverted.
std::wstring quoteArg(const juce::String& arg) {
  const std::wstring a = arg.toWideCharPointer();
  if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
  std::wstring out = L"\"";
  for (size_t i = 0;; ++i) {
    size_t slashes = 0;
    while (i < a.size() && a[i] == L'\\') {
      ++i;
      ++slashes;
    }
    if (i == a.size()) {
      out.append(slashes * 2, L'\\');
      break;
    }
    if (a[i] == L'"') {
      out.append(slashes * 2 + 1, L'\\');
    } else {
      out.append(slashes, L'\\');
    }
    out.push_back(a[i]);
  }
  out.push_back(L'"');
  return out;
}

void readLoop(HANDLE handle, std::shared_ptr<AgentProcess::Impl::Shared> shared, bool isErr, LineSplitter* splitter,
              std::function<void()> atEnd) {
  char buffer[16384];
  for (;;) {
    DWORD n = 0;
    if (!ReadFile(handle, buffer, sizeof(buffer), &n, nullptr) || n == 0) break;
    if (isErr) keepTail(*shared, buffer, n);
    else splitter->feed(buffer, n);
  }
  if (splitter != nullptr) splitter->flush();
  CloseHandle(handle);
  if (atEnd) atEnd();
  delete splitter;
}

}  // namespace

bool AgentProcess::start(const juce::StringArray& argv, const juce::File& workingDir, const juce::StringArray&,
                         juce::String& error) {
  stop();
  impl_ = std::make_unique<Impl>();
  if (argv.isEmpty()) {
    error = "no command";
    return false;
  }

  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr, errRead = nullptr, errWrite = nullptr;
  if (!CreatePipe(&inRead, &inWrite, &sa, 0) || !CreatePipe(&outRead, &outWrite, &sa, 0) ||
      !CreatePipe(&errRead, &errWrite, &sa, 0)) {
    error = "could not create pipes";
    for (HANDLE h : {inRead, inWrite, outRead, outWrite, errRead, errWrite})
      if (h != nullptr) CloseHandle(h);
    return false;
  }
  // Only the child's ends are inherited.
  SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

  std::wstring cmd;
  for (const auto& a : argv) {
    if (!cmd.empty()) cmd.push_back(L' ');
    cmd += quoteArg(a);
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = inRead;
  si.hStdOutput = outWrite;
  si.hStdError = errWrite;
  PROCESS_INFORMATION pi{};
  const std::wstring cwd = workingDir.getFullPathName().toWideCharPointer();
  std::vector<wchar_t> mutableCmd(cmd.begin(), cmd.end());
  mutableCmd.push_back(0);

  // The job ends the whole tree when we close it (or when this process dies).
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
  }

  const BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, nullptr,
                                 workingDir.isDirectory() ? cwd.c_str() : nullptr, &si, &pi);
  CloseHandle(inRead);
  CloseHandle(outWrite);
  CloseHandle(errWrite);
  if (!ok) {
    error = "could not start " + argv[0] + " (Windows error " + juce::String(static_cast<int>(GetLastError())) + ")";
    CloseHandle(inWrite);
    CloseHandle(outRead);
    CloseHandle(errRead);
    if (job != nullptr) CloseHandle(job);
    return false;
  }
  if (job != nullptr) AssignProcessToJobObject(job, pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);

  impl_->process = pi.hProcess;
  impl_->job = job;
  impl_->in = inWrite;
  impl_->started = true;

  auto shared = impl_->shared;
  auto owner = alive_;
  auto* splitter = new LineSplitter(shared, owner, &onLine);
  auto* exitTarget = &onExit;
  std::thread(readLoop, outRead, shared, false, splitter, [shared, owner, exitTarget] { postExit(shared, owner, exitTarget); })
      .detach();
  std::thread(readLoop, errRead, shared, true, nullptr, std::function<void()>{}).detach();
  return true;
}

bool AgentProcess::writeLine(const juce::String& line) {
  std::lock_guard<std::mutex> lock(impl_->writeMutex);
  if (impl_->in == nullptr) return false;
  const juce::String withEnd = line + "\n";
  const char* data = withEnd.toRawUTF8();
  DWORD left = static_cast<DWORD>(withEnd.getNumBytesAsUTF8());
  while (left > 0) {
    DWORD written = 0;
    if (!WriteFile(impl_->in, data, left, &written, nullptr) || written == 0) return false;
    data += written;
    left -= written;
  }
  return true;
}

void AgentProcess::stop() {
  if (impl_ == nullptr || !impl_->started) return;
  impl_->shared->live.store(false);
  {
    std::lock_guard<std::mutex> lock(impl_->writeMutex);
    if (impl_->in != nullptr) CloseHandle(impl_->in);
    impl_->in = nullptr;
  }
  if (impl_->job != nullptr) {
    TerminateJobObject(impl_->job, 1);
    CloseHandle(impl_->job);
    impl_->job = nullptr;
  } else if (impl_->process != nullptr) {
    TerminateProcess(impl_->process, 1);
  }
  if (impl_->process != nullptr) CloseHandle(impl_->process);
  impl_->process = nullptr;
  impl_->started = false;
}

bool AgentProcess::running() const {
  if (impl_ == nullptr || impl_->process == nullptr) return false;
  return WaitForSingleObject(impl_->process, 0) == WAIT_TIMEOUT;
}

#else  // POSIX

namespace {

void readLoop(int fd, std::shared_ptr<AgentProcess::Impl::Shared> shared, LineSplitter* splitter, std::function<void()> atEnd) {
  char buffer[16384];
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    if (splitter == nullptr) keepTail(*shared, buffer, static_cast<size_t>(n));
    else splitter->feed(buffer, static_cast<size_t>(n));
  }
  if (splitter != nullptr) splitter->flush();
  ::close(fd);
  if (atEnd) atEnd();
  delete splitter;
}

void setCloexec(int fd) { ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC); }

}  // namespace

bool AgentProcess::start(const juce::StringArray& argv, const juce::File& workingDir, const juce::StringArray& extraPath,
                         juce::String& error) {
  stop();
  impl_ = std::make_unique<Impl>();
  if (argv.isEmpty()) {
    error = "no command";
    return false;
  }

  // Standard input is a socket so a write to a child that died is an error
  // (MSG_NOSIGNAL / SO_NOSIGPIPE), not a SIGPIPE that would end the host.
  int inPair[2] = {-1, -1}, outPipe[2] = {-1, -1}, errPipe[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, inPair) != 0 || ::pipe(outPipe) != 0 || ::pipe(errPipe) != 0) {
    error = "could not create pipes";
    for (int fd : {inPair[0], inPair[1], outPipe[0], outPipe[1], errPipe[0], errPipe[1]})
      if (fd >= 0) ::close(fd);
    return false;
  }
  for (int fd : {inPair[0], inPair[1], outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) setCloexec(fd);
#ifdef SO_NOSIGPIPE
  int one = 1;
  ::setsockopt(inPair[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  // We only ever write; the child only reads.
  ::shutdown(inPair[0], SHUT_RD);

  // Everything the child needs is built before fork: after it, only
  // async-signal-safe calls.
  std::vector<std::string> args;
  for (const auto& a : argv) args.push_back(a.toStdString());
  std::vector<char*> argp;
  for (auto& a : args) argp.push_back(a.data());
  argp.push_back(nullptr);

  std::vector<std::string> env;
  juce::String path = juce::SystemStats::getEnvironmentVariable("PATH", "/usr/bin:/bin:/usr/sbin:/sbin");
  for (int i = extraPath.size(); --i >= 0;)
    if (!path.contains(extraPath[i])) path = extraPath[i] + ":" + path;
  for (char** e = environ; e != nullptr && *e != nullptr; ++e)
    if (std::strncmp(*e, "PATH=", 5) != 0) env.emplace_back(*e);
  env.push_back("PATH=" + path.toStdString());
  std::vector<char*> envp;
  for (auto& e : env) envp.push_back(e.data());
  envp.push_back(nullptr);
  const std::string cwd = workingDir.getFullPathName().toStdString();
  const bool haveCwd = workingDir.isDirectory();

  const pid_t pid = ::fork();
  if (pid < 0) {
    error = "fork failed";
    for (int fd : {inPair[0], inPair[1], outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) ::close(fd);
    return false;
  }
  if (pid == 0) {
    ::setsid();  // its own group, so stop() reaches its children too
    ::dup2(inPair[1], 0);
    ::dup2(outPipe[1], 1);
    ::dup2(errPipe[1], 2);
    if (haveCwd && ::chdir(cwd.c_str()) != 0) _exit(126);
    ::signal(SIGPIPE, SIG_DFL);
    ::execve(argp[0], argp.data(), envp.data());
    _exit(127);
  }
  ::close(inPair[1]);
  ::close(outPipe[1]);
  ::close(errPipe[1]);

  impl_->pid = pid;
  impl_->in = inPair[0];
  impl_->started = true;

  auto shared = impl_->shared;
  auto owner = alive_;
  auto* splitter = new LineSplitter(shared, owner, &onLine);
  auto* exitTarget = &onExit;
  std::thread(readLoop, outPipe[0], shared, splitter, [shared, owner, exitTarget] { postExit(shared, owner, exitTarget); })
      .detach();
  std::thread(readLoop, errPipe[0], shared, nullptr, std::function<void()>{}).detach();
  return true;
}

bool AgentProcess::writeLine(const juce::String& line) {
  std::lock_guard<std::mutex> lock(impl_->writeMutex);
  if (impl_->in < 0) return false;
  const juce::String withEnd = line + "\n";
  const char* data = withEnd.toRawUTF8();
  size_t left = withEnd.getNumBytesAsUTF8();
#ifdef MSG_NOSIGNAL
  constexpr int flags = MSG_NOSIGNAL;
#else
  constexpr int flags = 0;
#endif
  while (left > 0) {
    const ssize_t n = ::send(impl_->in, data, left, flags);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    data += n;
    left -= static_cast<size_t>(n);
  }
  return true;
}

void AgentProcess::stop() {
  if (impl_ == nullptr || !impl_->started) return;
  impl_->shared->live.store(false);
  {
    std::lock_guard<std::mutex> lock(impl_->writeMutex);
    if (impl_->in >= 0) ::close(impl_->in);
    impl_->in = -1;
  }
  const pid_t pid = impl_->pid;
  if (pid > 0) {
    ::kill(-pid, SIGTERM);
    // Give it a moment to exit cleanly, then make sure; reap it either way
    // so no zombie is left behind. Bounded: never stalls the UI for long.
    bool reaped = false;
    for (int i = 0; i < 20 && !reaped; ++i) {
      if (::waitpid(pid, nullptr, WNOHANG) == pid) reaped = true;
      else juce::Thread::sleep(10);
    }
    if (!reaped) {
      ::kill(-pid, SIGKILL);
      ::waitpid(pid, nullptr, 0);
    }
  }
  impl_->pid = -1;
  impl_->started = false;
}

bool AgentProcess::running() const {
  if (impl_ == nullptr || impl_->pid <= 0) return false;
  return ::waitpid(impl_->pid, nullptr, WNOHANG) == 0;
}

#endif

}  // namespace t3k::ui
