#include "oversub/process.hpp"

#include <filesystem>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace oversub {
namespace {

#if defined(_WIN32)
std::wstring widen(const std::string& text) {
  if (text.empty()) return std::wstring();
  // Paths that come from the standard library are in the system code page, not in
  // UTF-8: text that is not valid UTF-8 is read in that code page.
  UINT page = CP_UTF8;
  int size = ::MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, text.c_str(), static_cast<int>(text.size()),
                                   nullptr, 0);
  if (size == 0) {
    page = CP_ACP;
    size = ::MultiByteToWideChar(page, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
  }
  std::wstring wide(static_cast<std::size_t>(size), L'\0');
  ::MultiByteToWideChar(page, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), size);
  return wide;
}

std::wstring quote(const std::string& text) {
  std::wstring wide = widen(text);
  std::wstring out = L"\"";
  // The child splits its command line again: backslashes count twice before a
  // quote, whether it belongs to the text or closes the argument.
  std::size_t backslashes = 0;
  for (const wchar_t ch : wide) {
    if (ch == L'"') out.append(backslashes + 1, L'\\');
    backslashes = ch == L'\\' ? backslashes + 1 : 0;
    out += ch;
  }
  out.append(backslashes, L'\\');
  out += L"\"";
  return out;
}

// The standard streams of this process as handles a child may inherit. The child
// receives these and nothing else: no socket, no file of the durable store.
class SharedStreams {
 public:
  SharedStreams() = default;
  SharedStreams(const SharedStreams&) = delete;
  SharedStreams& operator=(const SharedStreams&) = delete;
  ~SharedStreams() {
    if (initialized_) ::DeleteProcThreadAttributeList(startup_.lpAttributeList);
    for (const HANDLE handle : shared_) ::CloseHandle(handle);
  }

  bool prepare() {
    startup_.StartupInfo.cb = sizeof(startup_);
    startup_.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup_.StartupInfo.hStdInput = share(STD_INPUT_HANDLE);
    startup_.StartupInfo.hStdOutput = share(STD_OUTPUT_HANDLE);
    startup_.StartupInfo.hStdError = share(STD_ERROR_HANDLE);
    if (shared_.empty()) return true;
    SIZE_T bytes = 0;
    (void)::InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    attributes_.resize(bytes);
    startup_.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes_.data());
    if (!::InitializeProcThreadAttributeList(startup_.lpAttributeList, 1, 0, &bytes)) return false;
    initialized_ = true;
    return ::UpdateProcThreadAttribute(startup_.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       shared_.data(), shared_.size() * sizeof(HANDLE), nullptr,
                                       nullptr) != 0;
  }

  bool any() const { return !shared_.empty(); }
  STARTUPINFOW* startup() { return &startup_.StartupInfo; }

 private:
  HANDLE share(DWORD which) {
    const HANDLE own = ::GetStdHandle(which);
    HANDLE copy = nullptr;
    if (own == nullptr || own == INVALID_HANDLE_VALUE) return nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), own, ::GetCurrentProcess(), &copy, 0, TRUE,
                           DUPLICATE_SAME_ACCESS)) {
      return nullptr;
    }
    shared_.push_back(copy);
    return copy;
  }

  STARTUPINFOEXW startup_{};
  std::vector<unsigned char> attributes_;
  std::vector<HANDLE> shared_;
  bool initialized_{false};
};
#endif

}  // namespace

ChildProcess::~ChildProcess() { reset(); }

ChildProcess::ChildProcess(ChildProcess&& other) noexcept {
#if defined(_WIN32)
  handle_ = other.handle_;
  other.handle_ = nullptr;
#else
  os_pid_ = other.os_pid_;
  other.os_pid_ = -1;
#endif
  pid_ = other.pid_;
  other.pid_ = 0;
}

ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
  if (this != &other) {
    reset();
#if defined(_WIN32)
    handle_ = other.handle_;
    other.handle_ = nullptr;
#else
    os_pid_ = other.os_pid_;
    other.os_pid_ = -1;
#endif
    pid_ = other.pid_;
    other.pid_ = 0;
  }
  return *this;
}

void ChildProcess::reset() {
#if defined(_WIN32)
  if (handle_ != nullptr) {
    ::CloseHandle(static_cast<HANDLE>(handle_));
    handle_ = nullptr;
  }
#else
  os_pid_ = -1;
#endif
  pid_ = 0;
}

bool ChildProcess::valid() const {
#if defined(_WIN32)
  return handle_ != nullptr;
#else
  return os_pid_ > 0;
#endif
}

Status ChildProcess::spawn(const ProcessSpec& spec) {
  if (spec.executable.empty()) {
    return Status::failure(StatusCode::InvalidArgument, ReasonCode::InvalidField, "executable path is empty");
  }
  if (valid()) {
    return Status::failure(StatusCode::AlreadyExists, ReasonCode::None, "process handle is already in use");
  }
#if defined(_WIN32)
  std::wstring command = quote(spec.executable);
  for (const auto& argument : spec.arguments) {
    command += L" ";
    command += quote(argument);
  }
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  STARTUPINFOW plain{};
  plain.cb = sizeof(plain);
  SharedStreams streams;
  if (spec.inherit_output && !streams.prepare()) {
    return Status::failure(StatusCode::IoError, ReasonCode::None,
                           "cannot share the standard streams, error " + std::to_string(::GetLastError()));
  }
  const bool share = spec.inherit_output && streams.any();
  PROCESS_INFORMATION info{};
  const std::wstring working = spec.working_directory.empty() ? std::wstring() : widen(spec.working_directory);
  const DWORD flags = spec.inherit_output ? (share ? EXTENDED_STARTUPINFO_PRESENT : 0) : CREATE_NO_WINDOW;
  if (!::CreateProcessW(widen(spec.executable).c_str(), mutable_command.data(), nullptr, nullptr,
                        share ? TRUE : FALSE, flags,
                        nullptr, working.empty() ? nullptr : working.c_str(),
                        share ? streams.startup() : &plain, &info)) {
    return Status::failure(StatusCode::IoError, ReasonCode::None,
                           "CreateProcess failed with error " + std::to_string(::GetLastError()));
  }
  ::CloseHandle(info.hThread);
  handle_ = info.hProcess;
  pid_ = static_cast<u32>(info.dwProcessId);
  return Status::success();
#else
  // Everything that allocates happens before the fork: another thread may hold the
  // allocator's lock, and the child would wait for it for ever.
  std::vector<char*> argv;
  argv.reserve(spec.arguments.size() + 2);
  argv.push_back(const_cast<char*>(spec.executable.c_str()));
  for (const auto& argument : spec.arguments) argv.push_back(const_cast<char*>(argument.c_str()));
  argv.push_back(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    return Status::failure(StatusCode::IoError, ReasonCode::None, "fork failed");
  }
  if (pid == 0) {
    if (!spec.working_directory.empty()) {
      if (::chdir(spec.working_directory.c_str()) != 0) ::_exit(127);
    }
    if (!spec.inherit_output) {
      const int silent = ::open("/dev/null", O_WRONLY);
      if (silent < 0 || ::dup2(silent, STDOUT_FILENO) < 0 || ::dup2(silent, STDERR_FILENO) < 0) ::_exit(127);
      if (silent > STDERR_FILENO) ::close(silent);
    }
    ::execv(spec.executable.c_str(), argv.data());
    ::_exit(127);
  }
  os_pid_ = pid;
  pid_ = static_cast<u32>(pid);
  return Status::success();
#endif
}

bool ChildProcess::running() {
  if (!valid()) return false;
#if defined(_WIN32)
  const DWORD result = ::WaitForSingleObject(static_cast<HANDLE>(handle_), 0);
  return result == WAIT_TIMEOUT;
#else
  // WNOWAIT leaves the exit status in place for wait().
  siginfo_t info{};
  int result = 0;
  do {
    result = ::waitid(P_PID, static_cast<id_t>(os_pid_), &info, WEXITED | WNOHANG | WNOWAIT);
  } while (result != 0 && errno == EINTR);
  return result == 0 && info.si_pid == 0;
#endif
}

Status ChildProcess::wait(u32& exit_code) {
  if (!valid()) {
    return Status::failure(StatusCode::InvalidArgument, ReasonCode::None, "process handle is not valid");
  }
#if defined(_WIN32)
  const DWORD result = ::WaitForSingleObject(static_cast<HANDLE>(handle_), INFINITE);
  if (result != WAIT_OBJECT_0) {
    return Status::failure(StatusCode::IoError, ReasonCode::None, "WaitForSingleObject failed");
  }
  DWORD code = 0;
  if (!::GetExitCodeProcess(static_cast<HANDLE>(handle_), &code)) {
    return Status::failure(StatusCode::IoError, ReasonCode::None, "GetExitCodeProcess failed");
  }
  exit_code = static_cast<u32>(code);
  reset();
  return Status::success();
#else
  int status = 0;
  pid_t result = 0;
  do {
    result = ::waitpid(static_cast<pid_t>(os_pid_), &status, 0);
  } while (result < 0 && errno == EINTR);
  if (result < 0) {
    return Status::failure(StatusCode::IoError, ReasonCode::None, "waitpid failed");
  }
  exit_code = WIFEXITED(status) ? static_cast<u32>(WEXITSTATUS(status)) : 1u;
  reset();
  return Status::success();
#endif
}

Status ChildProcess::terminate() {
  if (!valid()) {
    return Status::failure(StatusCode::InvalidArgument, ReasonCode::None, "process handle is not valid");
  }
#if defined(_WIN32)
  if (!::TerminateProcess(static_cast<HANDLE>(handle_), 1)) {
    return Status::failure(StatusCode::IoError, ReasonCode::None, "TerminateProcess failed");
  }
  return Status::success();
#else
  if (::kill(static_cast<pid_t>(os_pid_), SIGKILL) != 0) {
    return Status::failure(StatusCode::IoError, ReasonCode::None, "kill failed");
  }
  return Status::success();
#endif
}

Status current_executable_path(std::string& out) {
#if defined(_WIN32)
  std::vector<wchar_t> buffer(MAX_PATH);
  for (;;) {
    const DWORD length = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0) {
      return Status::failure(StatusCode::IoError, ReasonCode::None, "GetModuleFileName failed");
    }
    if (length < buffer.size()) {
      buffer.resize(length + 1);
      buffer[length] = L'\0';
      break;
    }
    buffer.resize(buffer.size() * 2);
  }
  const std::filesystem::path path(buffer.data());
  out = path.string();
  return Status::success();
#else
  std::error_code ec;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (ec) {
    return Status::failure(StatusCode::IoError, ReasonCode::None, "cannot resolve /proc/self/exe");
  }
  out = path.string();
  return Status::success();
#endif
}

Status current_executable_directory(std::string& out) {
  std::string path;
  Status status = current_executable_path(path);
  if (!status.ok()) return status;
  out = std::filesystem::path(path).parent_path().string();
  return Status::success();
}

}  // namespace oversub
