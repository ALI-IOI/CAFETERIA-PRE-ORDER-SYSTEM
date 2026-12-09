#include "email/email.h"
#include "auth/validation.h"
#include "storage/file_util.h"
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

bool loadSmtpConfig(const std::string& path, SmtpConfig& cfg, std::string& err) {
    std::ifstream in(path);
    if (!in) return true;
    std::string line, f[2];
    int lineNo = 0;
    while (std::getline(in, line)) {
        lineNo++;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            err = path + " line " + std::to_string(lineNo) + ": expected key=value";
            return false;
        }
        std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "host") cfg.host = value;
        else if (key == "port") {
            if (!parseIntStrict(value, cfg.port) || cfg.port < 1 || cfg.port > 65535) {
                err = path + " line " + std::to_string(lineNo) + ": bad port";
                return false;
            }
        } else if (key == "sender") cfg.sender = value;
        else if (key == "username") cfg.username = value;
        else if (key == "curl") cfg.curlPath = value;
        else {
            err = path + " line " + std::to_string(lineNo) + ": unknown key " + key;
            return false;
        }
    }
    return true;
}

bool smtpConfigured(const SmtpConfig& cfg) {
    return !cfg.host.empty() && cfg.host.find("[CONFIRM") == std::string::npos && validEmail(cfg.sender);
}

// ---- outbox -------------------------------------------------------------------

OutboxSender::OutboxSender(const std::string& dir) : dir_(dir), seq_(0), counted_(false) {
    std::lock_guard<std::mutex> lock(mu_);
    ready();
}

bool OutboxSender::ready() {
    if (counted_) return true;
    std::string err;
    if (!ensureDir(dir_, err)) return false;  // e.g. blocked: try again on the next send
    std::ifstream idx(dir_ + "/index.log");
    std::string line;
    while (std::getline(idx, line)) {
        if (!line.empty()) seq_++;
    }
    counted_ = true;
    return true;
}

bool OutboxSender::send(const Notification& n) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!ready()) return false;
    seq_++;
    char num[16];
    std::snprintf(num, sizeof num, "%06d", seq_);
    std::string name = std::string(num) + "_" + notifTypeName(n.type) + ".txt";
    std::string err;
    std::string content = "To: " + n.to + "\nSubject: " + n.subject + "\n\n" + n.body + "\n";
    if (!atomicWrite(dir_ + "/" + name, content, err)) return false;
    std::string subjectOneLine = n.subject;
    for (char& c : subjectOneLine) {
        if (c == '\n' || c == '\r' || c == '|') c = ' ';
    }
    return appendFile(dir_ + "/index.log",
                      std::string(num) + "|" + notifTypeName(n.type) + "|" + n.to + "|" +
                          std::to_string(n.reservationId) + "|" + subjectOneLine + "\n",
                      err);
}

// ---- SMTP via curl.exe ------------------------------------------------------------

static bool hasCRLF(const std::string& s) {
    return s.find('\r') != std::string::npos || s.find('\n') != std::string::npos;
}

bool buildSmtpMessage(const SmtpConfig& cfg, const Notification& n, std::string& out) {
    if (!validEmail(n.to) || hasCRLF(n.subject) || hasCRLF(cfg.sender)) return false;
    char date[64];
    std::time_t t = std::time(nullptr);
    std::tm g = {};
#ifdef _WIN32
    gmtime_s(&g, &t);
#else
    gmtime_r(&t, &g);
#endif
    std::strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S +0000", &g);

    out = "From: BAUSTK Cafeteria <" + cfg.sender + ">\r\n" + "To: " + n.to + "\r\n" + "Subject: " + n.subject +
          "\r\n" + "Date: " + date + "\r\n" + "MIME-Version: 1.0\r\n" +
          "Content-Type: text/plain; charset=UTF-8\r\n\r\n";
    for (char c : n.body) {
        if (c == '\n') out += "\r\n";
        else if (c != '\r') out += c;
    }
    out += "\r\n";
    return true;
}

static std::string quoteArg(const std::string& s) {
    return "\"" + s + "\"";  // inputs are validated: no quotes, spaces in paths only
}

void buildCurlArgs(const SmtpConfig& cfg, const std::string& to, const std::string& messagePath,
                   std::string (&args)[CURL_ARGS]) {
    const std::string list[CURL_ARGS] = {cfg.curlPath,
                                         "--silent",
                                         "--show-error",
                                         "--ssl-reqd",
                                         "--max-time",
                                         "60",
                                         "--url",
                                         "smtps://" + cfg.host + ":" + std::to_string(cfg.port),
                                         "--mail-from",
                                         cfg.sender,
                                         "--mail-rcpt",
                                         to,
                                         "--upload-file",
                                         messagePath,
                                         "-K",
                                         "-"};
    for (int i = 0; i < CURL_ARGS; i++) args[i] = list[i];
}

std::string buildCurlCommandLine(const SmtpConfig& cfg, const std::string& to, const std::string& messagePath) {
    std::string args[CURL_ARGS];
    buildCurlArgs(cfg, to, messagePath, args);
    std::string cmd = quoteArg(args[0]);
    for (int i = 1; i < CURL_ARGS; i++) cmd += " " + (args[i][0] == '-' ? args[i] : quoteArg(args[i]));
    return cmd;
}

SmtpCurlSender::SmtpCurlSender(const SmtpConfig& cfg, const std::string& tmpDir)
    : cfg_(cfg), tmpDir_(tmpDir), seq_(0) {
    std::string err;
    ensureDir(tmpDir_, err);
}

// curl config syntax: backslash and double quote must be escaped inside "...".
static std::string curlConfigEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out;
}

// The curl config is a few hundred bytes; this bounds it. On Windows curl is
// started before the config is written, so it may be bigger than the pipe's
// buffer. Elsewhere it is written first, into a pipe that holds at least 16 KB.
static const size_t MAX_CURL_INPUT = 16000;
static const int CURL_WAIT_SECONDS = 90;

#ifdef _WIN32
// Runs curl (no shell: CreateProcess starts it directly) with `input` on its
// standard input. True when it exits with 0 within CURL_WAIT_SECONDS.
static bool runCurl(const SmtpConfig& cfg, const std::string& to, const std::string& msgPath,
                    const std::string& input) {
    if (input.size() > MAX_CURL_INPUT) return false;
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE readEnd, writeEnd;
    if (!CreatePipe(&readEnd, &writeEnd, &sa, 0)) return false;
    SetHandleInformation(writeEnd, HANDLE_FLAG_INHERIT, 0);
    // curl inherits the pipe's read end and nothing else this process has open.
    bool started = false, ok = false;
    PROCESS_INFORMATION pi = {};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    char* attrBuf = new char[size];
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf;
    if (InitializeProcThreadAttributeList(attrs, 1, 0, &size)) {
        if (UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &readEnd, sizeof readEnd, nullptr,
                                      nullptr)) {
            STARTUPINFOEXA si = {};
            si.StartupInfo.cb = sizeof si;
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = readEnd;
            si.lpAttributeList = attrs;
            std::string cmd = buildCurlCommandLine(cfg, to, msgPath);
            started = CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                     &si.StartupInfo, &pi) != 0;
        }
        DeleteProcThreadAttributeList(attrs);
    }
    delete[] attrBuf;
    // Only curl holds the read end now: if it exits without reading, the write
    // below fails instead of waiting for a reader that will never come.
    CloseHandle(readEnd);
    if (!started) {
        CloseHandle(writeEnd);
        return false;
    }
    DWORD written = 0;
    bool wrote = WriteFile(writeEnd, input.data(), (DWORD)input.size(), &written, nullptr) && written == input.size();
    CloseHandle(writeEnd);  // curl reads the config, then end of input
    if (WaitForSingleObject(pi.hProcess, CURL_WAIT_SECONDS * 1000) == WAIT_OBJECT_0) {
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        ok = wrote && code == 0;
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return ok;
}
#else
// Runs curl (no shell: posix_spawnp starts it directly, found on PATH) with `input`
// on its standard input. True when it exits with 0 within CURL_WAIT_SECONDS.
static bool runCurl(const SmtpConfig& cfg, const std::string& to, const std::string& msgPath,
                    const std::string& input) {
    if (input.size() > MAX_CURL_INPUT) return false;
    std::string args[CURL_ARGS];
    buildCurlArgs(cfg, to, msgPath, args);
    char* argv[CURL_ARGS + 1];
    for (int i = 0; i < CURL_ARGS; i++) argv[i] = &args[i][0];
    argv[CURL_ARGS] = nullptr;

    int fds[2];
    if (pipe(fds) != 0) return false;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);  // only the copy made into stdin reaches curl
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    bool wrote = write(fds[1], input.data(), input.size()) == (ssize_t)input.size();
    close(fds[1]);  // curl reads the config, then end of input
    if (!wrote) {
        close(fds[0]);
        return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[0], 0);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[0]);
    if (rc != 0) return false;

    int status = 0;
    for (int tenths = 0;; tenths++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (r < 0) return false;
        if (tenths >= CURL_WAIT_SECONDS * 10) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return false;
        }
        struct timespec tenth = {0, 100000000};
        nanosleep(&tenth, nullptr);
    }
}
#endif

bool SmtpCurlSender::send(const Notification& n) {
    std::string msg;
    if (!buildSmtpMessage(cfg_, n, msg)) return false;
    const char* pw = std::getenv("CAFE_SMTP_PASSWORD");
    std::string user = cfg_.username.empty() ? cfg_.sender : cfg_.username;

    int seq;
    {
        std::lock_guard<std::mutex> lock(mu_);
        seq = ++seq_;
    }
    std::string msgPath = tmpDir_ + "/mail" + std::to_string(seq) + ".eml", err;
    if (!atomicWrite(msgPath, msg, err)) return false;
    // The login goes to curl through a pipe on its standard input (-K -), so the
    // password is never written to a file.
    bool ok = runCurl(cfg_, n.to, msgPath, "user = \"" + curlConfigEscape(user + ":" + (pw ? pw : "")) + "\"\n");
    std::remove(msgPath.c_str());
    return ok;
}

EmailSender* makeSender(const SmtpConfig& cfg, const std::string& outboxDir) {
    if (smtpConfigured(cfg)) return new SmtpCurlSender(cfg, outboxDir + "/smtp-tmp");
    return new OutboxSender(outboxDir);
}
