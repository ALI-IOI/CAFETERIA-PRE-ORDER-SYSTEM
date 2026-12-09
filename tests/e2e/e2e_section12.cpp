// End-to-end test of the proposal's testing plan (section 12) against the real
// server binary: fake clock, temp data dir, emails written to the outbox.
//
//   e2e_section12 <path to cafeteria_server.exe> <project root>
//
// Prints PASS/FAIL per check and exits with the number of failures.
#include "auth/auth.h"
#include "auth/user_store.h"
#include "httplib.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

static int g_failures = 0, g_checks = 0;
static std::atomic<int> g_floodWaits(0);  // 429s from the flood limit that the client waited out
static void check(bool ok, const char* name, const std::string& detail = "") {
    g_checks++;
    if (ok) {
        std::printf("PASS %s\n", name);
    } else {
        g_failures++;
        std::printf("FAIL %s  %s\n", name, detail.c_str());
    }
    std::fflush(stdout);
}

static bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// ---- server process ---------------------------------------------------------------

struct ServerProc {
#ifdef _WIN32
    PROCESS_INFORMATION pi = {};
#else
    pid_t pid = 0;
    long exitCode = -1;  // once reaped
#endif
    bool running = false;
};

// Waits up to ms for the process to end; true (and its exit code) once it has.
static bool procWait(ServerProc& sp, int ms, long& code) {
#ifdef _WIN32
    if (WaitForSingleObject(sp.pi.hProcess, (DWORD)ms) != WAIT_OBJECT_0) return false;
    DWORD c = 1;
    GetExitCodeProcess(sp.pi.hProcess, &c);
    code = (long)c;
    return true;
#else
    if (!sp.running) {  // already reaped
        code = sp.exitCode;
        return true;
    }
    for (int waited = 0;; waited += 20) {
        int status = 0;
        if (waitpid(sp.pid, &status, WNOHANG) == sp.pid) {
            code = sp.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            sp.running = false;  // reaped: nothing left to kill
            return true;
        }
        if (waited >= ms) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
#endif
}

static int freePort() {
    httplib::Server probe;
    int port = probe.bind_to_any_port("127.0.0.1");
    probe.stop();
    return port;
}

static std::string g_exe, g_root, g_work, g_data, g_config;
static int g_port = 0;
static bool g_behindHttps = false;  // start the server as if behind an https proxy

static bool startServer(ServerProc& sp, const std::string& fakeTime) {
#ifdef _WIN32
    std::string cmd = "\"" + g_exe + "\" --port " + std::to_string(g_port) + " --data \"" + g_data +
                      "\" --config \"" + g_config + "\" --seed \"" + g_root + "/seed\" --web \"" + g_root +
                      "/web\" --fake-clock " + fakeTime + " --tick-seconds 0" +
                      (g_behindHttps ? " --behind-https" : "");
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE log = CreateFileA((g_work + "/server.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOA si = {};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = log;
    si.hStdError = log;
    si.hStdInput = nullptr;
    bool ok = CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
                             &sp.pi) != 0;
    CloseHandle(log);
    if (!ok) return false;
#else
    std::string port = std::to_string(g_port), seed = g_root + "/seed", web = g_root + "/web";
    const char* argv[] = {g_exe.c_str(), "--port", port.c_str(), "--data", g_data.c_str(), "--config",
                          g_config.c_str(), "--seed", seed.c_str(), "--web", web.c_str(), "--fake-clock",
                          fakeTime.c_str(), "--tick-seconds", "0", nullptr, nullptr};
    if (g_behindHttps) argv[15] = "--behind-https";
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int log = open((g_work + "/server.log").c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log >= 0) {
            dup2(log, 1);
            dup2(log, 2);
        }
        execv(argv[0], (char* const*)argv);
        _exit(127);
    }
    sp.pid = pid;
#endif
    sp.running = true;
    httplib::Client c("127.0.0.1", g_port);
    for (int i = 0; i < 100; i++) {
        long code;
        if (procWait(sp, 0, code)) return false;  // exited at start-up
        auto r = c.Get("/api/health");
        if (r && r->status == 200) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

static void killServer(ServerProc& sp) {
#ifdef _WIN32
    if (sp.pi.hProcess == nullptr) return;
    if (sp.running) {
        TerminateProcess(sp.pi.hProcess, 1);  // simulates a crash / power cut
        WaitForSingleObject(sp.pi.hProcess, 5000);
    }
    CloseHandle(sp.pi.hProcess);
    CloseHandle(sp.pi.hThread);
    sp.pi = {};
#else
    if (!sp.running) return;
    kill(sp.pid, SIGKILL);  // simulates a crash / power cut
    waitpid(sp.pid, nullptr, 0);
#endif
    sp.running = false;
}

// ---- a "browser" with one session cookie -------------------------------------------

struct Browser {
    httplib::Client cli{"127.0.0.1", g_port};
    std::string cookie;
    Browser() {
        // Fail a stuck request quickly and visibly instead of waiting 5 minutes.
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(15, 0);
        cli.set_write_timeout(15, 0);
    }

    // Every request here comes from 127.0.0.1, so on a fast machine the login and
    // register calls can use up that address's flood allowance (a real-time token
    // bucket). Like a well-behaved client, wait as the 429's Retry-After says.
    httplib::Result post(const std::string& path, const httplib::Params& params, bool withHeader = true) {
        httplib::Headers h;
        if (withHeader) h.emplace("X-Cafe", "1");
        if (!cookie.empty()) h.emplace("Cookie", cookie);
        auto r = cli.Post(path, h, params);
        for (int tries = 0; tries < 30 && r && r->status == 429 && r->has_header("Retry-After"); tries++) {
            g_floodWaits++;
            std::this_thread::sleep_for(std::chrono::seconds(std::atoi(r->get_header_value("Retry-After").c_str())));
            r = cli.Post(path, h, params);
        }
        remember(r);
        return r;
    }
    httplib::Result postMultipart(const std::string& path, const httplib::UploadFormDataItems& items) {
        httplib::Headers h;
        h.emplace("X-Cafe", "1");
        if (!cookie.empty()) h.emplace("Cookie", cookie);
        auto r = cli.Post(path, h, items);
        remember(r);
        return r;
    }
    httplib::Result get(const std::string& path, const std::string& forwardedFor = "") {
        httplib::Headers h;
        if (!cookie.empty()) h.emplace("Cookie", cookie);
        if (!forwardedFor.empty()) h.emplace("X-Forwarded-For", forwardedFor);
        auto r = cli.Get(path, h);
        remember(r);
        return r;
    }
    void remember(const httplib::Result& r) {
        if (!r) return;
        std::string sc = r->get_header_value("Set-Cookie");
        if (sc.rfind("session=", 0) == 0) cookie = sc.substr(0, sc.find(';'));
    }
};

static int status(const httplib::Result& r) { return r ? r->status : -1; }
static std::string body(const httplib::Result& r) {
    return r ? r->body : "(no response: " + httplib::to_string(r.error()) + ")";
}

// ---- outbox ---------------------------------------------------------------------

struct Mail {
    std::string seq, type, to, resId, subject;
};
static const int MAX_MAILS = 2000;
static Mail g_mails[MAX_MAILS];
static int g_mailCount = 0;

static void readOutbox() {
    g_mailCount = 0;
    std::ifstream in(g_data + "/outbox/index.log");
    std::string line;
    while (std::getline(in, line) && g_mailCount < MAX_MAILS) {
        std::string f[5];
        int n = 0;
        size_t start = 0;
        for (size_t i = 0; i <= line.size() && n < 5; i++) {
            if (i == line.size() || (line[i] == '|' && n < 4)) {
                f[n++] = line.substr(start, i - start);
                start = i + 1;
            }
        }
        if (n == 5) g_mails[g_mailCount++] = {f[0], f[1], f[2], f[3], f[4]};
    }
}

static int countMails(const char* type, const std::string& to, int fromIndex = 0) {
    readOutbox();
    int n = 0;
    for (int i = fromIndex; i < g_mailCount; i++)
        if (g_mails[i].type == type && (to.empty() || g_mails[i].to == to)) n++;
    return n;
}

// Emails about one reservation (a person can hold several, each with its own confirmation).
static int countMailsFor(const char* type, long reservationId) {
    readOutbox();
    int n = 0;
    for (int i = 0; i < g_mailCount; i++)
        if (g_mails[i].type == type && g_mails[i].resId == std::to_string(reservationId)) n++;
    return n;
}

static std::string latestCode(const std::string& to) {
    readOutbox();
    for (int i = g_mailCount - 1; i >= 0; i--) {
        if (g_mails[i].type == "verification" && g_mails[i].to == to) {
            std::ifstream in(g_data + "/outbox/" + g_mails[i].seq + "_verification.txt");
            std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            size_t p = all.find("code is ");
            return p == std::string::npos ? "" : all.substr(p + 8, 6);
        }
    }
    return "";
}

// JSON helpers: the API returns flat, predictable JSON.
static std::string jsonStr(const std::string& json, const std::string& key) {
    std::string k = "\"" + key + "\":\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return "";
    p += k.size();
    return json.substr(p, json.find('"', p) - p);
}
static long jsonInt(const std::string& json, const std::string& key, size_t from = 0) {
    std::string k = "\"" + key + "\":";
    size_t p = json.find(k, from);
    if (p == std::string::npos) return -99999;
    return std::strtol(json.c_str() + p + k.size(), nullptr, 10);
}
// The "remaining" of a menu item by name.
static long remainingOf(const std::string& menuJson, const std::string& name) {
    size_t p = menuJson.find("\"name\":\"" + name + "\"");
    return p == std::string::npos ? -99999 : jsonInt(menuJson, "remaining", p);
}

// ---- setup ----------------------------------------------------------------------

static const char* PW = "studentpass1";
static std::string uniEmail(int i) { return "s" + std::to_string(i) + "@uni.example"; }
static std::string uniId(int i) { return "10000000000000" + std::string(i < 10 ? "0" : "") + std::to_string(i); }

static void writeFixtures() {
    // A server left over from an earlier, interrupted run would keep writing
    // into this folder: stop it first (its PID is in the lock file).
    {
        std::ifstream lock(g_data + "/server.lock");
        unsigned long pid = 0;
        if (lock >> pid && pid > 0) {
#ifdef _WIN32
            HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)pid);
            if (h != nullptr) {
                TerminateProcess(h, 1);
                WaitForSingleObject(h, 5000);
                CloseHandle(h);
            }
#else
            kill((pid_t)pid, SIGKILL);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
#endif
        }
    }
    fs::remove_all(g_work);
    fs::create_directories(g_data);
    fs::create_directories(g_config);
    std::ofstream app(g_config + "/app.cfg");
    app << "email_domain=uni.example\nsession_minutes=480\nlockout_failures=5\nlockout_minutes=15\n"
        << "code_minutes=15\ncooking_capacity=100\n";
    std::ofstream uni(g_config + "/university_list.csv");
    uni << "id,email,role,name,department\n"
        << "1000000000000030,orpheus@uni.example,student,Odysseus Ithaca,CSE\n"
        << "1000000000000050,ali@uni.example,student,Mohammad Ali Gazi,CSE\n"
        << "2000000000000001,teacher1@uni.example,teacher,Sample Teacher,EEE\n"
        << "3000000000000002,guard1@uni.example,employee,Sample Guard,Security\n"
        << "3000000000000001,,employee,Rahim Driver,Transport\n";
    for (int i = 1; i <= 13; i++) uni << uniId(i) << "," << uniEmail(i) << ",student,Student " << i << ",CSE\n";
    std::ofstream(g_config + "/staff_computers.txt") << "# the test computer is the counter PC\n127.0.0.1\n::1\n";
    std::ofstream smtp(g_config + "/smtp.cfg");
    smtp << "host=[CONFIRM]\nsender=[CONFIRM]\n";
    // Staff accounts are made by the administrator tool, never through the web.
    FakeClock clock;
    AuthState a;
    authInit(a, &clock, authDefaults());
    addStaff(a, "cafe.staff", "Cafeteria Staff", "staffpass123");
    // University staff without a university email: what the admin tool's add-person does.
    std::string err;
    uni.close();
    uniLoadCsv(a.uni, g_config + "/university_list.csv", err);
    addPerson(a, "3000000000000001", "rahim@example.com", PW);
    saveUsers(a.users, g_data, err);
    authFree(a);
}

static bool registerUser(Browser& b, const std::string& email, const std::string& id) {
    auto r = b.post("/api/register", {{"email", email}, {"id", id}, {"password", PW}});
    if (status(r) != 200) return false;
    r = b.post("/api/verify", {{"email", email}, {"code", latestCode(email)}, {"password", PW}});
    if (status(r) != 200) return false;
    r = b.post("/api/login", {{"email", email}, {"password", PW}});
    return status(r) == 200;
}

static std::string reserveRes(Browser& b, int item, const std::string& qty) {
    return body(b.post("/api/reservations", {{"item", std::to_string(item)}, {"quantity", qty}}));
}

const int KHICHURI = 0, FRIED_RICE = 1, TEHARI = 2, LAYS = 5;  // indices in seed/menu.txt

static int realMain(int argc, char** argv);

int main(int argc, char** argv) {
    try {
        return realMain(argc, argv);
    } catch (const std::exception& e) {
        std::printf("FAIL uncaught exception: %s\n", e.what());
        std::fflush(stdout);
        return 99;
    }
}

static int realMain(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: e2e_section12 <server exe> <project root>\n");
        return 2;
    }
    g_exe = argv[1];
    g_root = argv[2];
    g_work = (fs::temp_directory_path() / "cafeteria_e2e").string();
    g_data = g_work + "/data";
    g_config = g_work + "/config";
    writeFixtures();
    g_port = freePort();

    ServerProc server;
    if (!startServer(server, "2026-10-23T08:00")) {
        std::printf("FAIL server did not start (see %s/server.log)\n", g_work.c_str());
        return 1;
    }

    Browser anon, orpheus, ali, teacher, staff, s[13];

    // ---- 12.1 registration ------------------------------------------------------
    auto r = anon.post("/api/register", {{"email", "other@example.com"}, {"id", "1000000000000030"}, {"password", PW}});
    check(status(r) == 400 && has(body(r), "university email"), "12.1 non-university email rejected", body(r));
    r = anon.post("/api/register", {{"email", "orpheus@uni.example"}, {"id", "1000000000000070"}, {"password", PW}});
    check(status(r) == 400 && has(body(r), "not on the university"), "12.1 unlisted ID rejected", body(r));
    r = orpheus.post("/api/register", {{"email", "orpheus@uni.example"}, {"id", "1000000000000030"}, {"password", PW}});
    check(status(r) == 200 && latestCode("orpheus@uni.example").size() == 6, "12.1 valid registration sends a code",
          body(r));
    std::string code = latestCode("orpheus@uni.example");
    r = orpheus.post("/api/verify",
                  {{"email", "orpheus@uni.example"}, {"code", code == "000000" ? "111111" : "000000"}, {"password", PW}});
    check(status(r) == 400, "12.1 wrong verification code rejected", body(r));
    r = orpheus.post("/api/verify", {{"email", "orpheus@uni.example"}, {"code", code}, {"password", "someone-elses-pw"}});
    check(status(r) == 400, "review: verify with a different password refused (no takeover)", body(r));
    r = orpheus.post("/api/register", {{"email", "orpheus@uni.example"}, {"id", "1000000000000030"}, {"password", PW}});
    code = latestCode("orpheus@uni.example");
    r = orpheus.post("/api/verify", {{"email", "orpheus@uni.example"}, {"code", code}, {"password", PW}});
    check(status(r) == 200, "12.1 correct verification code accepted", body(r));
    r = orpheus.post("/api/login", {{"email", "orpheus@uni.example"}, {"password", PW}});
    check(status(r) == 200 && !orpheus.cookie.empty(), "12.1 verified student can log in", body(r));
    std::string sc = r ? r->get_header_value("Set-Cookie") : "";
    check(has(sc, "HttpOnly") && has(sc, "SameSite=Strict"), "security: session cookie is HttpOnly + SameSite", sc);

    // ---- 12.2 roles and interfaces --------------------------------------------------
    check(registerUser(ali, "ali@uni.example", "1000000000000050"), "setup: ali registered");
    check(registerUser(teacher, "teacher1@uni.example", "2000000000000001"), "setup: teacher registered");
    r = orpheus.get("/api/me");
    check(jsonStr(body(r), "role") == "student" && jsonStr(body(r), "universityId") == "1000000000000030",
          "12.2 student sees student profile (university ID)", body(r));
    r = teacher.get("/api/me");
    check(jsonStr(body(r), "role") == "teacher" && jsonStr(body(r), "department") == "EEE",
          "12.2 teacher sees teacher profile (department)", body(r));
    r = staff.post("/api/login", {{"email", "cafe.staff"}, {"password", "staffpass123"}});
    check(status(r) == 401, "12.2 staff cannot use the public login", body(r));
    r = staff.post("/api/staff/login", {{"login", "cafe.staff"}, {"password", "staffpass123"}});
    check(status(r) == 200, "12.2 staff log in through the staff portal", body(r));
    r = orpheus.post("/api/staff/login", {{"login", "orpheus@uni.example"}, {"password", PW}});
    check(status(r) == 401, "12.2 student cannot use the staff login", body(r));
    r = orpheus.get("/staff/portal.html");
    check(status(r) == 302 && has(r->get_header_value("Location"), "/staff/login.html"),
          "12.2 student opening the staff portal page is redirected", std::to_string(status(r)));
    r = staff.get("/staff/portal.html");
    check(status(r) == 200 && has(body(r), "<html"), "12.2 staff can open the staff portal page");
    r = orpheus.post("/api/staff/stock", {{"item", std::to_string(LAYS)}, {"value", "50"}});
    check(status(r) == 403, "review: student_cannot_call_staff_api", body(r));
    r = orpheus.get("/api/staff/reservations");
    check(status(r) == 403, "review: student cannot list all reservations", body(r));
    r = staff.get("/api/menu");
    check(status(r) == 403, "12.2 staff do not use the student menu API", body(r));
    r = anon.get("/api/menu");
    check(status(r) == 401, "security: menu needs a login", body(r));
    r = orpheus.post("/api/reservations", {{"item", "2"}, {"quantity", "1"}}, false);
    check(status(r) == 403, "security: POST without X-Cafe header refused (CSRF)", body(r));

    // ---- 12.3 reserve ------------------------------------------------------------------
    int mailsBefore = (readOutbox(), g_mailCount);
    std::string res = reserveRes(orpheus, TEHARI, "1");
    check(has(res, "\"ok\":true") && jsonStr(res, "code") == "R-0001", "12.3 valid reservation confirmed", res);
    r = orpheus.get("/api/reservations/mine");
    check(has(body(r), "\"code\":\"R-0001\"") && has(body(r), "\"status\":\"Reserved\""),
          "12.3 reservation appears in My Reservations", body(r));
    check(countMails("confirmation", "orpheus@uni.example", mailsBefore) == 1, "12.3 confirmation email sent");
    r = ali.get("/api/reservations/mine");
    check(!has(body(r), "R-0001"), "privacy: other users do not see the reservation", body(r));

    // ---- 12.4 sold out and per-user limit -----------------------------------------------
    r = staff.post("/api/staff/limit", {{"item", std::to_string(FRIED_RICE)}, {"value", "1"}});
    check(status(r) == 200, "setup: staff set Fried Rice limit to 1", body(r));
    res = reserveRes(ali, FRIED_RICE, "1");
    check(has(res, "\"ok\":true"), "12.4 last Fried Rice portion reserved", res);
    std::string aliFriedRice = std::to_string(jsonInt(res, "id"));
    r = teacher.post("/api/reservations", {{"item", std::to_string(FRIED_RICE)}, {"quantity", "1"}});
    check(status(r) == 409 && has(body(r), "Not enough portions"), "12.4 sold-out item rejected", body(r));
    r = orpheus.post("/api/reservations", {{"item", std::to_string(TEHARI)}, {"quantity", "2"}});
    check(status(r) == 409 && has(body(r), "per-person limit"), "12.4 more than the per-user limit rejected",
          body(r));
    r = orpheus.post("/api/reservations", {{"item", std::to_string(LAYS)}, {"quantity", "1"}});
    check(status(r) == 400 && has(body(r), "view-only"), "12.4 packaged item cannot be reserved", body(r));

    // ---- 12.5 cancel before the deadline ------------------------------------------------
    long before = remainingOf(body(ali.get("/api/menu")), "Khichuri");
    res = reserveRes(ali, KHICHURI, "1");
    std::string aliKhichuri = std::to_string(jsonInt(res, "id"));
    long during = remainingOf(body(ali.get("/api/menu")), "Khichuri");
    r = orpheus.post("/api/reservations/cancel", {{"id", aliKhichuri}});
    check(status(r) == 404, "review: cannot_cancel_others", body(r));
    r = ali.post("/api/reservations/cancel", {{"id", aliKhichuri}});
    long after = remainingOf(body(ali.get("/api/menu")), "Khichuri");
    check(status(r) == 200 && during == before - 1 && after == before,
          "12.5 cancel before deadline returns the portion",
          std::to_string(before) + "/" + std::to_string(during) + "/" + std::to_string(after));

    // ---- addition #1: waitlist for a sold-out item ------------------------------------------
    const std::string FR = std::to_string(FRIED_RICE);
    r = teacher.post("/api/waitlist/join", {{"item", FR}, {"quantity", "1"}});
    check(status(r) == 200 && jsonInt(body(r), "position") == 1, "waitlist: join sold-out Fried Rice at position 1",
          body(r));
    r = teacher.post("/api/waitlist/join", {{"item", FR}, {"quantity", "1"}});
    check(status(r) == 409 && has(body(r), "already on the waitlist"), "waitlist: joining twice refused", body(r));
    r = orpheus.post("/api/waitlist/join", {{"item", std::to_string(TEHARI)}, {"quantity", "1"}});
    check(status(r) == 409 && has(body(r), "still available"), "waitlist: cannot join while portions remain", body(r));
    {
        std::string m = body(teacher.get("/api/menu"));
        size_t frPos = m.find("\"name\":\"Fried Rice\"");
        check(jsonInt(m, "yourPosition", frPos) == 1 && jsonInt(m, "waiting", frPos) == 1,
              "waitlist: menu shows the person's place in line", m);
    }
    readOutbox();
    int wlFrom = g_mailCount;
    r = ali.post("/api/reservations/cancel", {{"id", aliFriedRice}});
    check(status(r) == 200 && countMails("confirmation", "teacher1@uni.example", wlFrom) == 1,
          "waitlist: a cancellation gives the portion to the first person waiting, with email", body(r));
    r = teacher.get("/api/reservations/mine");
    check(has(body(r), "\"item\":\"Fried Rice\"") && remainingOf(body(ali.get("/api/menu")), "Fried Rice") == 0,
          "waitlist: promoted person now holds the reservation; portion used once", body(r));

    // ---- review: concurrent last portion --------------------------------------------------
    for (int i = 1; i <= 12; i++) registerUser(s[i], uniEmail(i), uniId(i));
    staff.post("/api/staff/limit", {{"item", std::to_string(KHICHURI)}, {"value", "1"}});
    std::atomic<int> okCount(0), soldOut(0);
    std::thread threads[10];
    for (int i = 0; i < 10; i++) {
        threads[i] = std::thread([&, i]() {
            std::string b = reserveRes(s[i + 1], KHICHURI, "1");
            if (has(b, "\"ok\":true")) okCount++;
            else if (has(b, "Not enough portions")) soldOut++;
        });
    }
    for (auto& t : threads) t.join();
    check(okCount == 1 && soldOut == 9, "review: concurrent_last_portion (10 at once, 1 left)",
          std::to_string(okCount.load()) + " ok, " + std::to_string(soldOut.load()) + " sold out");
    r = s[6].post("/api/waitlist/join", {{"item", std::to_string(KHICHURI)}, {"quantity", "1"}});
    check(status(r) == 200, "waitlist: s6 joins the sold-out Khichuri waitlist", body(r));

    // ---- FIFO scenario on Tehari: orpheus(R-0001), teacher, s11 (cancels), s12 ------------
    reserveRes(teacher, TEHARI, "1");
    res = reserveRes(s[11], TEHARI, "1");
    std::string s11Id = std::to_string(jsonInt(res, "id"));
    res = reserveRes(s[12], TEHARI, "1");
    std::string s12Id = std::to_string(jsonInt(res, "id"));
    s[11].post("/api/reservations/cancel", {{"id", s11Id}});
    r = s[12].get("/api/reservations/mine");
    check(has(body(r), "\"ahead\":2"), "queue: s12 sees 2 orders ahead (orpheus, teacher; s11 cancelled)", body(r));

    // ---- cutoff boundary: advance the fake clock 08:00 -> 09:59 -> 10:00 ---------------------
    r = staff.post("/api/dev/advance", {{"minutes", "119"}});
    check(jsonStr(body(r), "now") == "09:59", "setup: clock at 09:59", body(r));
    res = reserveRes(s[3], TEHARI, "1");
    check(has(res, "\"ok\":true"), "12.4 reservation at 09:59 accepted", res);
    std::string s3Id = std::to_string(jsonInt(res, "id"));
    staff.post("/api/dev/advance", {{"minutes", "1"}});
    r = s[4].post("/api/reservations", {{"item", std::to_string(TEHARI)}, {"quantity", "1"}});
    check(status(r) == 409 && has(body(r), "cutoff"), "12.4 reservation at 10:00 (cutoff) rejected", body(r));
    check(countMails("waitlist-closed", "s6@uni.example") == 1 &&
              countMails("waitlist-closed", "teacher1@uni.example") == 0,
          "waitlist: closes at the cutoff with one email to each person still waiting");
    long tehariBefore = remainingOf(body(s[12].get("/api/menu")), "Tehari");
    r = s[12].post("/api/reservations/cancel", {{"id", s12Id}});
    long tehariAfter = remainingOf(body(s[12].get("/api/menu")), "Tehari");
    check(status(r) == 409 && has(body(r), "deadline") && tehariAfter == tehariBefore,
          "12.5 cancel after deadline refused, portion not returned", body(r));
    s[3].post("/api/reservations/cancel", {{"id", s3Id}});  // also refused (after deadline)

    // ---- 12.6 ready emails FIFO, skipping cancelled -----------------------------------------
    readOutbox();
    int readyFrom = g_mailCount;
    r = staff.post("/api/staff/ready", {{"item", std::to_string(TEHARI)}, {"portions", "0"}});
    check(jsonInt(body(r), "madeReady") == 4 && jsonInt(body(r), "skipped") == 1, "12.6 mark ready: 4 ready, 1 skipped",
          body(r));
    readOutbox();
    std::string order;
    for (int i = readyFrom; i < g_mailCount; i++)
        if (g_mails[i].type == "ready") order += g_mails[i].to + " ";
    check(order == "orpheus@uni.example teacher1@uni.example s12@uni.example s3@uni.example ",
          "12.6 ready emails in FIFO order, cancelled skipped", order);
    check(countMails("ready", "s11@uni.example") == 0, "12.6 cancelled reservation gets no ready email");

    // ---- order tokens: the public board and the staff counter ----------------------------------
    {
        Browser guest;
        std::string board = body(guest.get("/api/tokens/board"));
        check(has(board, "\"ok\":true") && has(board, "\"ready\":[{") && !has(board, "@"),
              "tokens: public board lists ready tokens and no emails or names", board.substr(0, 200));
        r = guest.post("/api/staff/tokens/handover", {{"token", "1"}});
        check(status(r) == 401 || status(r) == 403 || status(r) == 404, "tokens: hand-over needs a staff login", body(r));
        r = staff.post("/api/staff/tokens/handover", {{"token", "999"}});
        check(status(r) == 404 && has(body(r), "No order today has that token"), "tokens: unknown token refused", body(r));
        r = staff.post("/api/staff/tokens/handover", {{"token", "abc"}});
        check(status(r) == 400, "tokens: a token that is not a number is refused", body(r));
        std::string list = body(staff.get("/api/staff/tokens"));
        check(has(list, "\"tokens\":[{") && has(list, "\"user\":\"orpheus@uni.example\""),
              "tokens: staff see today's tokens with their owners", list.substr(0, 200));
    }

    // ---- 12.7 reminders, collected, restart, expiry --------------------------------------------
    staff.post("/api/dev/advance", {{"minutes", "60"}});  // 11:00
    check(countMails("reminder", "orpheus@uni.example") == 1 && countMails("reminder", "teacher1@uni.example") == 1,
          "12.7 first hourly reminder at 11:00");
    r = staff.get("/api/staff/reservations?q=R-0001");
    check(has(body(r), "\"code\":\"R-0001\"") && !has(body(r), "R-0002"), "staff search by reservation ID", body(r));
    r = staff.get("/api/staff/reservations?q=R-0001' OR 1=1");
    check(status(r) == 400, "12.9 special characters in search rejected", body(r));
    r = staff.post("/api/staff/collected", {{"id", "1"}});
    check(status(r) == 200, "12.7 staff mark R-0001 collected", body(r));
    staff.post("/api/dev/advance", {{"minutes", "60"}});  // 12:00
    check(countMails("reminder", "orpheus@uni.example") == 1 && countMails("reminder", "teacher1@uni.example") == 2,
          "12.7 reminders stop after collection, continue for others");

    // ---- 12.8 undo a staff action -----------------------------------------------------------------
    r = staff.post("/api/staff/stock", {{"item", std::to_string(LAYS)}, {"value", "25"}});
    check(status(r) == 200, "setup: staff set Lays stock 25", body(r));
    r = staff.post("/api/staff/undo", {});
    std::string ov = body(staff.get("/api/staff/overview"));
    size_t laysPos = ov.find("Spanish Tomato Tango (25 g)\"");
    // '>' arrives JSON-escaped as > (the server escapes < and > in all JSON text)
    check(status(r) == 200 && has(body(r), "Spanish Tomato Tango (25 g) stock 0 -\\u003e 25") && jsonInt(ov, "stock", laysPos) == 0,
          "12.8 undo restores Lays stock", body(r));

    // ---- 12.10 restart: crash the server at 12:00 and start it again -------------------------
    killServer(server);
    check(startServer(server, "2026-10-23T12:00"), "12.10 server restarts on the same data");
    r = orpheus.get("/api/me");
    check(status(r) == 401, "12.10 sessions are not kept across restart (log in again)", body(r));
    {
        std::ifstream lk(g_data + "/server.lock");
        std::string before((std::istreambuf_iterator<char>(lk)), std::istreambuf_iterator<char>());
        int savedPort = g_port;
        g_port = freePort();
        ServerProc second;
        bool started = startServer(second, "2026-10-23T12:00");
        long code = -1;
        if (!procWait(second, 5000, code)) code = -1;
        killServer(second);
        g_port = savedPort;
        std::ifstream lk2(g_data + "/server.lock");
        std::string after((std::istreambuf_iterator<char>(lk2)), std::istreambuf_iterator<char>());
        httplib::Client c("127.0.0.1", g_port);
        auto h = c.Get("/api/health");
        check(!started && code == 1 && !before.empty() && after == before && h && h->status == 200,
              "review: second server on the same data folder refuses, first keeps its lock",
              "exit=" + std::to_string(code) + " lock " + before + " -> " + after);
    }
    orpheus.post("/api/login", {{"email", "orpheus@uni.example"}, {"password", PW}});
    teacher.post("/api/login", {{"email", "teacher1@uni.example"}, {"password", PW}});
    staff.post("/api/staff/login", {{"login", "cafe.staff"}, {"password", "staffpass123"}});
    r = orpheus.get("/api/reservations/mine");
    check(has(body(r), "\"code\":\"R-0001\"") && has(body(r), "\"status\":\"Collected\""),
          "12.10 users and reservations restored", body(r));
    r = ali.post("/api/login", {{"email", "ali@uni.example"}, {"password", PW}});
    std::string menu = body(ali.get("/api/menu"));
    check(remainingOf(menu, "Fried Rice") == 0 && remainingOf(menu, "Khichuri") == 0, "12.10 menu and portions restored",
          menu);
    r = staff.post("/api/staff/undo", {});
    check(status(r) == 409 && has(body(r), "no staff action"), "12.8/12.10 stack empty after restart: nothing to undo",
          body(r));
    readOutbox();
    int afterRestart = g_mailCount;
    staff.post("/api/dev/advance", {{"minutes", "300"}});  // 17:00 = 7 h after ready
    check(countMails("ready", "", afterRestart) == 0, "12.10 no duplicate ready emails after restart");
    check(countMails("reminder", "teacher1@uni.example") == 6, "12.7 six hourly reminders in the 7-hour window",
          std::to_string(countMails("reminder", "teacher1@uni.example")));
    check(countMails("expired", "teacher1@uni.example") == 1 && countMails("expired", "orpheus@uni.example") == 0,
          "12.7 expiry email when the window ends (not for collected food)");
    r = teacher.get("/api/reservations/mine");
    check(has(body(r), "\"status\":\"Expired\""), "12.7 uncollected reservation is Expired", body(r));

    // ---- 12.9 invalid input ---------------------------------------------------------------------
    r = orpheus.post("/api/reservations", {{"item", std::to_string(TEHARI)}, {"quantity", "-1"}});
    check(status(r) == 400, "12.9 negative quantity rejected", body(r));
    r = orpheus.post("/api/reservations", {{"item", std::to_string(TEHARI)}, {"quantity", "abc"}});
    check(status(r) == 400, "12.9 non-numeric quantity rejected", body(r));
    r = orpheus.post("/api/reservations", {{"item", "999"}, {"quantity", "1"}});
    check(status(r) == 400, "12.9 unknown item rejected", body(r));
    r = anon.post("/api/register", {{"email", std::string(5000, 'a') + "@uni.example"}, {"id", "1"}, {"password", PW}});
    check(status(r) == 400 || status(r) == 413, "12.9 very long text rejected", std::to_string(status(r)));
    r = anon.post("/api/login", {{"email", "<script>alert(1)</script>"}, {"password", "x"}});
    check(status(r) == 401 && !has(body(r), "<script>"), "12.9 special characters handled safely", body(r));
    r = staff.post("/api/staff/settings", {{"key", "cutoff"}, {"value", "25:99"}});
    check(status(r) == 400, "12.9 invalid time setting rejected", body(r));
    Browser attacker;
    int lastStatus = 0;
    std::string lastBody;
    for (int i = 0; i < 5; i++) {
        r = attacker.post("/api/login", {{"email", "ali@uni.example"}, {"password", "wrong-password"}});
        lastStatus = status(r);
        lastBody = body(r);
    }
    r = attacker.post("/api/login", {{"email", "ali@uni.example"}, {"password", PW}});
    check(lastStatus == 401 && status(r) == 423 && has(body(r), "wait"),
          "12.9 wrong passwords make that address wait, even with the right password", lastBody + " / " + body(r));

    // ---- settings changed by staff -------------------------------------------------------------
    r = staff.post("/api/staff/settings", {{"key", "cutoff"}, {"value", "18:00"}});
    check(status(r) == 200, "staff change cutoff to 18:00", body(r));
    s[5].post("/api/login", {{"email", uniEmail(5)}, {"password", PW}});  // sessions ended at the restart
    res = reserveRes(s[5], TEHARI, "1");
    check(has(res, "\"ok\":true"), "reservation allowed again after cutoff moved", res);

    // ---- addition #2: email retry when sending fails ----------------------------------------
    // Block the outbox (a file where the folder should be) so every send fails.
    killServer(server);
    fs::rename(g_data + "/outbox", g_data + "/outbox_saved");
    { std::ofstream blocker(g_data + "/outbox"); blocker << "blocked"; }
    check(startServer(server, "2026-10-23T17:10"), "setup: restart with the email outbox blocked");
    staff.post("/api/staff/login", {{"login", "cafe.staff"}, {"password", "staffpass123"}});
    // s5 already has a confirmation from today (and may have won the Khichuri race), so
    // count the emails for this reservation, not every confirmation s5 ever got.
    s[5].post("/api/login", {{"email", uniEmail(5)}, {"password", PW}});
    res = reserveRes(s[5], TEHARI, "1");
    long retryId = jsonInt(res, "id");
    std::string ov2 = body(staff.get("/api/staff/overview"));
    check(has(res, "\"ok\":true") && jsonInt(ov2, "emailsWaiting") == 1,
          "email retry: a failed confirmation waits in the retry queue", res + " " + ov2.substr(0, 200));
    fs::remove(g_data + "/outbox");
    fs::rename(g_data + "/outbox_saved", g_data + "/outbox");
    staff.post("/api/dev/advance", {{"minutes", "1"}});
    ov2 = body(staff.get("/api/staff/overview"));
    check(jsonInt(ov2, "emailsWaiting") == 0 && countMailsFor("confirmation", retryId) == 1,
          "email retry: sent one minute later once the outbox works again",
          ov2.substr(0, 120) + " ... emailsWaiting=" + std::to_string(jsonInt(ov2, "emailsWaiting")) +
              " confirmations-for-" + std::to_string(retryId) + "=" +
              std::to_string(countMailsFor("confirmation", retryId)) +
              " outbox-is-dir=" + std::to_string(fs::is_directory(g_data + "/outbox")));

    // ---- hardening: headers, page paths, the dev route, codes, sessions, parallel guesses ---
    {
        Browser guest;
        auto home = guest.get("/");
        std::string csp = home ? home->get_header_value("Content-Security-Policy") : "";
        check(has(csp, "base-uri 'none'") && has(csp, "object-src 'none'") && home &&
                  !home->has_header("Strict-Transport-Security"),
              "hardening: CSP forbids <base> and plugins; no HSTS without --behind-https", csp);
        int upper = status(guest.get("/Menu.html")), dotted = status(guest.get("/menu.html.")),
            spaced = status(guest.get("/account.html%20")), stream = status(guest.get("/menu.html::$DATA"));
        check(upper == 302 && dotted == 404 && spaced == 404 && stream == 404,
              "hardening: a page path in another case or with a trailing dot or space needs a login",
              std::to_string(upper) + " " + std::to_string(dotted) + " " + std::to_string(spaced) + " " +
                  std::to_string(stream));

        httplib::Client raw("127.0.0.1", g_port);
        auto d1 = raw.Post("/api/dev/advance", httplib::Headers{{"X-Cafe", "1"}, {"Host", "evil.example"}},
                           httplib::Params{{"minutes", "1"}});
        auto d2 = raw.Post("/api/dev/advance", httplib::Headers{{"X-Cafe", "1"}, {"X-Forwarded-For", "203.0.113.9"}},
                           httplib::Params{{"minutes", "1"}});
        check(status(d1) == 403 && status(d2) == 403,
              "hardening: the dev clock refuses a foreign Host (DNS rebinding) and proxied requests",
              std::to_string(status(d1)) + " " + std::to_string(status(d2)));

        const std::string s13 = uniEmail(13);
        Browser reg;
        readOutbox();
        int codeFrom = g_mailCount;
        auto r1 = reg.post("/api/register", {{"email", s13}, {"id", uniId(13)}, {"password", PW}});
        auto r2 = reg.post("/api/register", {{"email", s13}, {"id", uniId(13)}, {"password", "otherpass99"}});
        check(status(r1) == 200 && status(r2) == 429 && has(body(r2), "less than a minute ago") &&
                  countMails("verification", s13, codeFrom) == 1,
              "hardening: a second code request within a minute sends no email and says so",
              body(r2) + " codes=" + std::to_string(countMails("verification", s13, codeFrom)));
        auto v = reg.post("/api/verify", {{"email", s13}, {"code", latestCode(s13)}, {"password", PW}});
        check(status(v) == 200, "hardening: the first password still completes the registration", body(v));

        Browser oldest;
        oldest.post("/api/login", {{"email", s13}, {"password", PW}});
        static Browser more[10];
        for (auto& b : more) b.post("/api/login", {{"email", s13}, {"password", PW}});
        check(status(oldest.get("/api/me")) == 401 && status(more[9].get("/api/me")) == 200,
              "hardening: an 11th login signs out the oldest session, never refuses",
              std::to_string(status(oldest.get("/api/me"))));

        // six wrong passwords at once: the throttle still holds and other requests keep moving
        std::atomic<int> lockedReplies(0);
        std::thread guesses[6];
        for (auto& g : guesses)
            g = std::thread([&]() {
                Browser b;
                if (status(b.post("/api/login", {{"email", s13}, {"password", "wrong-guess-1"}})) == 423) lockedReplies++;
            });
        long long worstMs = 0;
        for (int k = 0; k < 6; k++) {
            auto t0 = std::chrono::steady_clock::now();
            guest.get("/api/public/info");
            long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (ms > worstMs) worstMs = ms;
        }
        for (auto& g : guesses) g.join();
        Browser after;
        auto locked = after.post("/api/login", {{"email", s13}, {"password", PW}});
        check(lockedReplies >= 1 && status(locked) == 423, "hardening: parallel wrong passwords still hit the throttle",
              std::to_string(lockedReplies.load()) + " / " + body(locked));
        check(worstMs < 150, "hardening: other requests are served while passwords are checked",
              "slowest " + std::to_string(worstMs) + " ms");
    }

    // ---- redesign: public info, staff-managed items, pictures, tray -----------------------
    {
        Browser guest;
        r = guest.get("/api/public/info");
        check(status(r) == 200 && jsonStr(body(r), "cutoff") == "18:00" && !has(body(r), "@"),
              "redesign: public_info_without_login", body(r));
        r = staff.post("/api/staff/items", {{"category", "Fresh food"}, {"name", "Biryani"}, {"kind", "fresh"},
                                            {"price", "150"}, {"amount", "10"}});
        int idx = (int)jsonInt(body(r), "index");
        check(status(r) == 200 && idx == 24, "redesign: staff adds an item after the 24 seed items", body(r));
        const std::string IDX = std::to_string(idx);
        s[9].post("/api/login", {{"email", uniEmail(9)}, {"password", PW}});
        std::string menu9 = body(s[9].get("/api/menu"));
        size_t bp = menu9.find("\"name\":\"Biryani\"");
        check(bp != std::string::npos && jsonInt(menu9, "price", bp) == 150,
              "redesign: staff_adds_item_student_sees_it (with price)", menu9.substr(0, 200));

        const std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, 'p');
        r = staff.postMultipart("/api/staff/items/image",
                                {{"item", IDX, "", ""}, {"image", png, "biryani.png", "image/png"}});
        std::string img = jsonStr(body(r), "image");
        auto served = guest.get(img);
        check(status(r) == 200 && img.rfind("/images/item-" + IDX + "-", 0) == 0 && status(served) == 200 &&
                  served->get_header_value("Content-Type") == "image/png" && served->body == png,
              "redesign: upload_picture_then_served", body(r));
        r = staff.postMultipart("/api/staff/items/image",
                                {{"item", IDX, "", ""}, {"image", "<html>hi</html>", "evil.png", "image/png"}});
        check(status(r) == 400, "redesign: non_image_upload_refused", body(r));
        r = s[9].postMultipart("/api/staff/items/image",
                               {{"item", IDX, "", ""}, {"image", png, "x.png", "image/png"}});
        check(status(r) == 403, "redesign: student_cannot_upload", body(r));
        r = guest.post("/api/register",
                       {{"email", std::string(5000, 'a') + "@uni.example"}, {"id", "1"}, {"password", PW}});
        check(status(r) == 413, "redesign: other_routes_keep_4kb_limit", std::to_string(status(r)));
        r = guest.postMultipart("/api/login",
                                {{"email", std::string(1024 * 1024, 'a'), "", ""}, {"password", PW, "", ""}});
        check(status(r) == 413, "redesign: multipart_body_keeps_4kb_limit", std::to_string(status(r)));

        r = staff.post("/api/staff/items", {{"category", "Fresh food"}, {"name", "<b>Halwa</b>"}, {"kind", "fresh"},
                                            {"price", "40"}, {"amount", "5"}});
        std::string m2 = body(s[9].get("/api/menu"));
        check(status(r) == 200 && has(m2, "\\u003cb\\u003eHalwa") && !has(m2, "<b>Halwa"),
              "redesign: item_name_shown_as_text", body(r));

        r = staff.post("/api/staff/items/available", {{"item", IDX}, {"available", "0"}});
        std::string m3 = body(s[9].get("/api/menu"));
        auto rr = s[9].post("/api/reservations", {{"item", IDX}, {"quantity", "1"}});
        check(status(r) == 200 && !has(m3, "Biryani") && has(body(rr), "not available"),
              "redesign: unavailable_item_hidden_and_refused", body(rr));
        staff.post("/api/staff/items/available", {{"item", IDX}, {"available", "1"}});

        // removing an item: retired, not erased (Halwa was added right after Biryani)
        const std::string HALWA = std::to_string(std::stoi(IDX) + 1);
        r = s[9].post("/api/staff/items/remove", {{"item", HALWA}});
        check(status(r) == 403, "remove: student_cannot_remove_items", body(r));
        r = staff.post("/api/staff/items/remove", {{"item", HALWA}});
        std::string m4 = body(s[9].get("/api/menu")), ov4 = body(staff.get("/api/staff/overview"));
        // the undo history still names it ("Removed ..."), so look at the item records only
        check(status(r) == 200 && !has(m4, "Halwa") && !has(ov4, "\"name\":\"\\u003cb\\u003eHalwa"),
              "remove: item gone from the menu and the staff lists", body(r));
        int picsBefore = 0;
        for (auto& e : fs::directory_iterator(g_data + "/images")) picsBefore += e.is_regular_file() ? 1 : 0;
        r = staff.postMultipart("/api/staff/items/image",
                                {{"item", HALWA, "", ""}, {"image", png, "halwa.png", "image/png"}});
        int picsAfter = 0;
        for (auto& e : fs::directory_iterator(g_data + "/images")) picsAfter += e.is_regular_file() ? 1 : 0;
        check(status(r) == 400 && picsAfter == picsBefore, "remove: no picture is stored for a removed item",
              body(r) + " files " + std::to_string(picsBefore) + "->" + std::to_string(picsAfter));
        r = staff.post("/api/staff/undo", {});
        check(status(r) == 200 && has(body(s[9].get("/api/menu")), "Halwa"), "remove: undo brings it back", body(r));
        // s8 holds a Biryani (past the cancel deadline, so it stays; later checks use s9 and the teacher)
        s[8].post("/api/login", {{"email", uniEmail(8)}, {"password", PW}});
        auto held = s[8].post("/api/reservations", {{"item", IDX}, {"quantity", "1"}});
        r = staff.post("/api/staff/items/remove", {{"item", IDX}});
        check(has(body(held), "\"ok\":true") && status(r) == 409 && has(body(r), "still has reservations"),
              "remove: refused while reserved", body(held) + " / " + body(r));
        if (status(r) == 200) staff.post("/api/staff/undo", {});  // keep Biryani for the checks below

        r = s[9].post("/api/reservations/batch",
                      {{"items", IDX + ":1," + std::to_string(TEHARI) + ":5"}});
        std::string mine9 = body(s[9].get("/api/reservations/mine"));
        check((status(r) == 400 || status(r) == 409) && has(body(r), "Tehari") && !has(mine9, "Biryani"),
              "redesign: tray with one bad line reserves nothing and names the dish", body(r));
        readOutbox();
        int trayFrom = g_mailCount;
        r = s[9].post("/api/reservations/batch", {{"items", IDX + ":1," + std::to_string(TEHARI) + ":1"}});
        mine9 = body(s[9].get("/api/reservations/mine"));
        check(status(r) == 200 && jsonInt(body(r), "total") == 150 && has(mine9, "Biryani") && has(mine9, "Tehari") &&
                  countMails("confirmation", "s9@uni.example", trayFrom) == 1,
              "redesign: tray reserves every dish with one confirmation email", body(r));
        const std::string tok = jsonStr(body(r), "tokenText");
        check(tok.size() >= 3 && has(mine9, "\"tokenText\":\"" + tok + "\"") &&
                  mine9.find("\"tokenText\":\"" + tok + "\"") != mine9.rfind("\"tokenText\":\"" + tok + "\""),
              "tokens: the whole tray shares one token, shown on My reservations", body(r));

        // ---- teachers' specials, coupons and the staff order list ----
        teacher.post("/api/login", {{"email", "teacher1@uni.example"}, {"password", PW}});
        r = staff.post("/api/staff/items", {{"category", "Fresh food"}, {"name", "Morog Polao"}, {"kind", "fresh"},
                                            {"price", "200"}, {"amount", "10"}, {"teachers", "1"}});
        const std::string MP = std::to_string(jsonInt(body(r), "index"));
        std::string sm = body(s[9].get("/api/menu")), tm = body(teacher.get("/api/menu"));
        check(status(r) == 200 && !has(sm, "Morog Polao") && has(tm, "Morog Polao") && has(tm, "\"teachersOnly\":true"),
              "specials: a teachers' special shows only on teachers' menus", body(r));
        r = s[9].post("/api/reservations", {{"item", MP}, {"quantity", "1"}});
        check(status(r) == 403 && has(body(r), "teachers' special"), "specials: a student cannot reserve it", body(r));
        r = s[9].post("/api/staff/items/teachers", {{"item", IDX}, {"teachersOnly", "1"}});
        check(status(r) == 401 || status(r) == 403, "specials: only staff choose who can order", body(r));

        r = s[9].post("/api/staff/coupons", {{"code", "TEACH20"}, {"occasion", "Teachers Day"}, {"kind", "percent"},
                                             {"value", "20"}, {"audience", "teacher"}});
        check(status(r) == 401 || status(r) == 403, "coupons: only staff make coupons", body(r));
        r = staff.post("/api/staff/coupons", {{"code", "teach20"}, {"occasion", "Teachers Day"}, {"kind", "percent"},
                                              {"value", "20"}, {"audience", "teacher"}, {"from", ""}, {"to", ""},
                                              {"maxUses", "50"}});
        auto again = staff.post("/api/staff/coupons", {{"code", "TEACH20"}, {"occasion", "Again"}, {"kind", "fixed"},
                                                       {"value", "20"}, {"audience", "everyone"}});
        auto bad = staff.post("/api/staff/coupons", {{"code", "BIG"}, {"occasion", "Too much"}, {"kind", "percent"},
                                                     {"value", "150"}, {"audience", "everyone"}});
        check(status(r) == 200 && has(body(r), "TEACH20") && status(again) == 409 && status(bad) == 400,
              "coupons: staff make a coupon; duplicates and 150 % are refused",
              body(r) + " / " + body(again) + " / " + body(bad));
        check(!has(body(s[9].get("/api/coupons/today")), "TEACH20") && has(body(teacher.get("/api/coupons/today")), "TEACH20"),
              "coupons: offers list only what each person may use");
        r = s[9].post("/api/coupons/check", {{"code", "TEACH20"}, {"items", IDX + ":1"}});
        check(status(r) == 403 && has(body(r), "not for your group"), "coupons: a student cannot use a teachers' coupon", body(r));
        r = teacher.post("/api/coupons/check", {{"code", " teach20 "}, {"items", MP + ":2"}});
        check(status(r) == 200 && jsonInt(body(r), "subtotal") == 400 && jsonInt(body(r), "discount") == 80 &&
                  jsonInt(body(r), "total") == 320,
              "coupons: check shows 20 % off a 400 taka tray", body(r));
        r = teacher.post("/api/reservations/batch", {{"items", MP + ":2"}, {"coupon", "TEACH20"}});
        const std::string ttok = jsonStr(body(r), "tokenText");
        check(status(r) == 200 && jsonInt(body(r), "discount") == 80 && jsonInt(body(r), "total") == 320,
              "coupons: the teacher reserves the special with the coupon", body(r));
        r = teacher.post("/api/reservations/batch", {{"items", IDX + ":1"}, {"coupon", "TEACH20"}});  // refused: nothing booked
        check(status(r) == 409 && has(body(r), "already used"), "coupons: once a day per person", body(r));

        std::string orders = body(staff.get("/api/staff/orders"));
        size_t tpos = orders.find("\"tokenText\":\"" + ttok + "\""), spos = orders.find("\"tokenText\":\"" + tok + "\"");
        check(has(orders, "\"role\":\"teacher\"") && has(orders, "\"coupon\":\"TEACH20\"") &&
                  has(orders, "\"toPay\":320") && tpos != std::string::npos && spos != std::string::npos && tpos < spos,
              "orders: staff see every order, newest first, with the coupon and what to pay", orders.substr(0, 300));
        r = s[9].get("/api/staff/orders");
        check(status(r) == 401 || status(r) == 403, "orders: only staff see the order list", body(r));

        std::string cl = body(staff.get("/api/staff/coupons"));
        check(has(cl, "\"uses\":1") && has(cl, "\"maxUses\":50") && has(cl, "Working today"),
              "coupons: staff list counts the use", cl.substr(0, 300));
        r = staff.post("/api/staff/coupons/active", {{"code", "TEACH20"}, {"active", "0"}});
        check(status(r) == 200 && !has(body(teacher.get("/api/coupons/today")), "TEACH20"),
              "coupons: a coupon switched off leaves the offers", body(r));
        r = staff.post("/api/staff/coupons/remove", {{"code", "TEACH20"}});
        check(status(r) == 200 && !has(body(staff.get("/api/staff/coupons")), "TEACH20"), "coupons: staff remove a coupon",
              body(r));
        r = staff.post("/api/staff/items/teachers", {{"item", MP}, {"teachersOnly", "0"}});
        check(status(r) == 200 && has(body(s[9].get("/api/menu")), "Morog Polao"),
              "specials: staff open the dish to everyone again", body(r));
    }

    // ---- order history and My account --------------------------------------------------
    {
        r = staff.post("/api/dev/advance", {{"minutes", "420"}});  // 17:11 + 7 h = 00:11 next day
        check(jsonStr(body(r), "now") == "00:11", "setup: clock moved past midnight (day rollover)", body(r));
        teacher.post("/api/login", {{"email", "teacher1@uni.example"}, {"password", PW}});
        std::string th = body(teacher.get("/api/reservations/history"));
        check(has(th, "\"ok\":true") && has(th, "Tehari") && has(th, "Fried Rice") && has(th, "\"status\":\"Expired\""),
              "history: yesterday's orders listed after midnight", th.substr(0, 300));
        check(th.find("Tehari") < th.find("Fried Rice"), "history: newest first (merge sort)", th.substr(0, 300));
        check(!has(th, "Biryani"), "history: only your own orders");
        r = anon.get("/api/reservations/history");
        check(status(r) == 401, "history: needs a login", body(r));

        s[10].post("/api/login", {{"email", uniEmail(10)}, {"password", PW}});
        r = s[10].post("/api/account/password", {{"current", "not-my-password"}, {"password", "another-pass-1"}});
        check(status(r) == 401, "account: wrong current password refused", body(r));
        r = s[10].post("/api/account/password", {{"current", PW}, {"password", "another-pass-1"}});
        check(status(r) == 200 && status(s[10].get("/api/me")) == 200,
              "account: password changed, this session stays signed in", body(r));
        Browser other;
        r = other.post("/api/login", {{"email", uniEmail(10)}, {"password", PW}});
        auto r2 = other.post("/api/login", {{"email", uniEmail(10)}, {"password", "another-pass-1"}});
        check(status(r) == 401 && status(r2) == 200, "account: old password no longer works, new one does",
              body(r) + " / " + body(r2));
        r = staff.post("/api/account/password", {{"current", "staffpass123"}, {"password", "x-new-pass-1"}});
        check(status(r) == 403, "account: staff use the admin tool, not this page", body(r));
    }

    // ---- university staff (employees) ----------------------------------------------------
    // Runs last: reservation codes earlier in the suite are fixed (R-0001...). Each
    // reservation here is cancelled at once so portion counts stay unchanged.
    {
        Browser guard, rahim;
        bool reg = registerUser(guard, "guard1@uni.example", "3000000000000002");
        std::string gm = body(guard.get("/api/me"));
        std::string gr = reserveRes(guard, KHICHURI, "1");
        check(reg && jsonStr(gm, "role") == "employee" && has(gr, "\"ok\":true"),
              "employee: registers with a university email and reserves", gm + " / " + gr);
        guard.post("/api/reservations/cancel", {{"id", std::to_string(jsonInt(gr, "id"))}});

        r = anon.post("/api/register", {{"email", "rahim@uni.example"}, {"id", "3000000000000001"}, {"password", PW}});
        check(status(r) == 400 && has(body(r), "Ask the cafeteria office"),
              "employee: blank-email row refused with the office message", body(r));

        int before = countMails("confirmation", "rahim@example.com");
        r = rahim.post("/api/login", {{"email", "rahim@example.com"}, {"password", PW}});
        std::string rr = reserveRes(rahim, KHICHURI, "1");
        check(status(r) == 200 && has(rr, "\"ok\":true") && countMails("confirmation", "rahim@example.com") == before + 1,
              "employee: admin-added account logs in, reserves, gets the confirmation email", rr);
        rahim.post("/api/reservations/cancel", {{"id", std::to_string(jsonInt(rr, "id"))}});

        Browser page;
        std::string copy = body(page.get("/")) + body(page.get("/login.html")) + body(page.get("/register.html"));
        check(has(body(page.get("/")), "university staff") &&
                  has(body(page.get("/login.html")), "university staff") &&
                  has(body(page.get("/register.html")), "university staff") &&
                  has(body(page.get("/js/api.js")), "University staff"),
              "pages: copy names university staff", copy.substr(0, 120));
        check(!has(body(page.get("/register.html")), "Student or teacher") &&
                  !has(body(page.get("/login.html")), "University email") &&
                  !has(body(page.get("/staff/login.html")), "Student &amp; teacher") &&
                  !has(body(page.get("/staff/login.html")), "Student & teacher"),
              "pages: no copy that leaves out university staff");
    }

    // ---- hidden staff terminal ------------------------------------------------------------
    {
        Browser guest, student;
        auto sl = student.post("/api/login", {{"email", "orpheus@uni.example"}, {"password", PW}});
        bool noLinks = status(sl) == 200;
        std::string where = noLinks ? "" : "login=" + std::to_string(status(sl)) + " " + body(sl) + " ";
        for (const char* page : {"/", "/login.html", "/register.html"})
            if (has(body(guest.get(page)), "/staff/")) noLinks = false, where += std::string(page) + " links ";
        for (const char* page : {"/menu.html", "/reservations.html", "/account.html"}) {
            auto pr = student.get(page);
            if (status(pr) != 200 || has(body(pr), "/staff/"))
                noLinks = false, where += std::string(page) + "=" + std::to_string(status(pr)) + " ";
        }
        check(noLinks, "staff hidden: no public page links to /staff/", where);
        // The staff pages' own scripts live under /staff/ too, so they are hidden with them.
        std::string portalHtml = body(staff.get("/staff/portal.html"));
        check(has(portalHtml, "/staff/staff-portal.js") && status(guest.get("/staff/staff-portal.js")) == 200 &&
                  has(body(guest.get("/staff/login.html")), "/staff/staff-login.js") &&
                  status(guest.get("/staff/staff-login.js")) == 200,
              "staff hidden: staff scripts are served from /staff/", portalHtml.substr(0, 80));

        killServer(server);
        std::ofstream(g_config + "/staff_computers.txt") << "# only the counter PC\n10.20.30.40\n";
        check(startServer(server, "2026-10-24T09:00"), "setup: restart with a counter PC that is not this computer");
        auto missingGet = guest.get("/no-such-page.html");
        auto missingPost = guest.post("/api/no-such-route", {{"x", "1"}});
        bool same = true;
        std::string seen;
        for (const char* path : {"/staff/login.html", "/staff/portal.html", "/api/staff/overview"}) {
            auto r2 = guest.get(path);
            if (status(r2) != status(missingGet) || body(r2) != body(missingGet)) same = false, seen += path;
        }
        auto lr = guest.post("/api/staff/login", {{"login", "cafe.staff"}, {"password", "staffpass123"}});
        if (status(lr) != status(missingPost) || body(lr) != body(missingPost)) same = false, seen += " login";
        check(same && status(missingGet) == 404, "staff hidden: pages and APIs answer like a missing page",
              seen + " " + std::to_string(status(missingGet)));
        bool tricks = true;
        seen.clear();
        for (const char* path : {"/STAFF/login.html", "/Staff/portal.html", "/staff", "/api/staff", "/x/../staff/login.html",
                                 "/staff./login.html", "/staff%2e/login.html", "/staff./portal.html",
                                 "/staff::$INDEX_ALLOCATION/login.html", "/js/staff-portal.js", "/js/staff-login.js",
                                 "/staff/staff-portal.js"}) {
            auto r2 = guest.get(path);
            if (status(r2) != status(missingGet) || body(r2) != body(missingGet))
                tricks = false, seen += std::string(path) + "=" + std::to_string(status(r2)) + " ";
        }
        check(tricks, "staff_hidden_case_and_path_tricks", seen);

        killServer(server);
        std::ofstream(g_config + "/staff_computers.txt") << "# no counter PCs listed yet\n";
        check(startServer(server, "2026-10-24T09:00"), "setup: restart with an empty counter list");
        std::ifstream logIn(g_work + "/server.log");
        std::string log((std::istreambuf_iterator<char>(logIn)), std::istreambuf_iterator<char>());
        check(has(log, "NOTICE: config/staff_computers.txt is empty - the staff terminal opens only on this computer.") &&
                  status(guest.get("/staff/login.html")) == 200,
              "staff hidden: empty list prints the notice and the page opens");

        // Behind the https proxy every request comes from this computer; the staff
        // terminal must go by the address the proxy forwards, not by 127.0.0.1.
        killServer(server);
        std::ofstream(g_config + "/staff_computers.txt") << "# only the counter PC\n10.20.30.40\n";
        g_behindHttps = true;
        check(startServer(server, "2026-10-24T09:00"), "setup: restart behind the https proxy");
        int counter = status(guest.get("/staff/login.html", "10.20.30.40"));
        int other = status(guest.get("/staff/login.html", "10.9.9.9"));
        int noHeader = status(guest.get("/staff/login.html"));
        check(counter == 200 && other == 404 && noHeader == 404,
              "staff hidden: behind the proxy the forwarded address decides",
              std::to_string(counter) + " " + std::to_string(other) + " " + std::to_string(noHeader));
        killServer(server);
        g_behindHttps = false;
        std::ofstream(g_config + "/staff_computers.txt") << "# no counter PCs listed yet\n";
        check(startServer(server, "2026-10-24T09:00"), "setup: restart without the proxy");
    }

    // ---- eggshell theme ---------------------------------------------------------------------
    {
        Browser guest;
        auto mins = [](const std::string& hhmm) {
            return hhmm.size() == 5 ? std::stoi(hhmm.substr(0, 2)) * 60 + std::stoi(hhmm.substr(3, 2)) : -1;
        };
        std::string info = body(guest.get("/api/public/info"));
        int now = mins(jsonStr(info, "now")), cutoff = mins(jsonStr(info, "cutoff"));
        bool openBefore = has(info, "\"open\":true");
        if (cutoff > now) staff.post("/api/dev/advance", {{"minutes", std::to_string(cutoff - now + 1)}});
        std::string after = body(guest.get("/api/public/info"));
        check(now >= 0 && now < cutoff && openBefore && has(after, "\"open\":false"),
              "theme: public info says whether orders are open", info + " / " + after);
        std::string css = body(guest.get("/css/app.css"));
        check(!has(css, "prefers-color-scheme") && has(css, "color-scheme: light") && has(css, "--page: #FBF1E4") &&
                  has(css, "--bar: #B42318") && has(css, "--field: #FFFAF3") && !has(css, "campus-hero"),
              "theme: one light chili-and-rice theme, no dark-mode stylesheet", css.substr(0, 80));
    }

    std::printf("(stopping server)\n");
    std::fflush(stdout);
    killServer(server);
    std::printf("(server stopped)\n");
    std::fflush(stdout);
    if (g_floodWaits > 0) std::printf("(waited out the login flood limit %d time(s))\n", g_floodWaits.load());
    std::printf("\n%d checks, %d passed, %d failed\n", g_checks, g_checks - g_failures, g_failures);
    std::fflush(stdout);
    return g_failures;
}
