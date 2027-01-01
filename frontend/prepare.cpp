#include "prepare.h"

#include <cstdio>
#include <cstdlib>

namespace fe {
namespace {
// powershell -File tools\setup.ps1 with its output on `out`; in a job of its own, so that closing this program
// (or RecompLauncher's Cancel) also ends the compilers it started.
bool start_script(const Paths& p, const SetupArgs& a, HANDLE out, HANDLE* job, HANDLE* process) {
  std::string folder = a.game;
  while (!folder.empty() && (folder.back() == '\\' || folder.back() == '/')) folder.pop_back();  // no \" at the end
  std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " +
                     quote(p.root + "\\tools\\installer\\setup.ps1") + L" -Launcher";
  if (!folder.empty()) cmd += L" -GameFolder " + quote(folder);
  if (!a.tool.empty()) cmd += L" -DolphinTool " + quote(a.tool);
  if (!a.jobs.empty()) cmd += L" -Jobs " + quote(a.jobs);
  if (!a.install.empty()) cmd += L" -InstallTools " + quote(a.install);
  if (!a.accept.empty()) cmd += L" -AcceptLicenses " + quote(a.accept);
  *job = CreateJobObjectW(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
  li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(*job, JobObjectExtendedLimitInformation, &li, sizeof li);
  SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  STARTUPINFOW si{sizeof si};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = si.hStdError = out;
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, wide(p.root).c_str(), &si, &pi)) {
    CloseHandle(*job);
    *job = nullptr;
    return false;
  }
  AssignProcessToJobObject(*job, pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  *process = pi.hProcess;
  return true;
}
}  // namespace

int run_prepare(const Paths& p, const SetupArgs& args) {
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), own = nullptr, job = nullptr, process = nullptr;
  if (!out || out == INVALID_HANDLE_VALUE) out = own = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (!start_script(p, args, out, &job, &process)) return kExitCannotStart;
  WaitForSingleObject(process, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process, &code);
  CloseHandle(process);
  CloseHandle(job);
  if (const std::string why = code ? std::string() : not_ready_reason(p); !why.empty()) {  // starting it would only say "not built"
    const std::string m = "SETUP STOPPED: " + why + "\n";
    DWORD n;
    WriteFile(out, m.data(), DWORD(m.size()), &n, nullptr);
    code = 1;
  }
  if (own) CloseHandle(own);
  return int(code);
}

void Setup::start(const Paths& p, const SetupArgs& a) {
  stop();
  args = a;
  needs_tool = tool_ = false;
  missing.clear(), missing_.clear();
  progress = at_ = 0;
  text = line_ = "Starting";
  last_.clear();
  code_ = -1;
  if (!exists(p.root + "\\tools\\installer\\setup.ps1")) {  // the .exe alone, started inside the ZIP
    state = kFailed;
    text = place_problem(p);
    return;
  }
  HANDLE rd = nullptr, wr = nullptr, process = nullptr;
  SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
  CreatePipe(&rd, &wr, &sa, 0);
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  const bool ok = start_script(p, args, wr, &job_, &process);
  CloseHandle(wr);
  if (!ok) {
    CloseHandle(rd);
    state = kFailed;
    text = "Windows PowerShell could not be started; it is part of Windows 10 and 11.";
    return;
  }
  state = kRunning;
  reader_ = std::thread([this, rd, process] { read(rd, process); });
}

void Setup::read(HANDLE pipe, HANDLE process) {
  std::string buf;
  bool stopped = false;
  char b[4096];
  DWORD n;
  while (ReadFile(pipe, b, sizeof b, &n, nullptr) && n) {
    buf.append(b, n);
    for (size_t e; (e = buf.find('\n')) != std::string::npos; buf.erase(0, e + 1)) {
      std::string l = buf.substr(0, e);
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      if (l.empty()) continue;
      std::lock_guard<std::mutex> lk(mu_);
      if (l.rfind("progress ", 0) == 0) {
        char* end = nullptr;
        at_ = std::strtof(l.c_str() + 9, &end);
        line_ = *end ? end + 1 : "";
      } else if (l.rfind("missing-tools ", 0) == 0) {
        missing_ = l.substr(14);
      } else if (l.rfind("wrong-input ", 0) == 0) {
        tool_ = l.rfind("wrong-input dolphintool", 0) == 0;
      } else {
        const bool stop = l.rfind("SETUP STOPPED: ", 0) == 0;  // the reason, then what to do about it
        last_ = stop ? l.substr(15) : stopped ? last_ + " " + l : l;
        stopped |= stop;
      }
    }
  }
  CloseHandle(pipe);
  WaitForSingleObject(process, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process, &code);
  CloseHandle(process);
  code_ = int(code & 0x7FFFFFFF);
}

bool Setup::poll() {
  if (state != kRunning || !reader_.joinable()) return false;  // (the previews have no reader)
  const int code = code_;
  {
    std::lock_guard<std::mutex> lk(mu_);
    text = line_;
    progress = at_;
    needs_tool = tool_;
    missing = missing_;
    if (code > 0) text = last_.empty() ? "The set-up stopped (code " + std::to_string(code) + ")." : last_;
  }
  if (code < 0) return false;
  state = code ? kFailed : kDone;
  reader_.join();
  CloseHandle(job_);
  job_ = nullptr;
  return true;
}

void Setup::stop() {
  if (job_) TerminateJobObject(job_, 1);
  if (reader_.joinable()) reader_.join();
  if (job_) CloseHandle(job_);
  job_ = nullptr;
  if (state == kRunning) state = kIdle;
}
}  // namespace fe
