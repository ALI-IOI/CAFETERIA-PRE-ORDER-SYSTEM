#include "auth/auth.h"
#include "auth/crypto.h"
#include "auth/validation.h"

AuthConfig authDefaults() {
    AuthConfig c;
    c.emailDomain = "";
    c.sessionMinutes = 8 * 60;
    c.lockoutFailures = 5;
    c.lockoutMinutes = 15;
    c.codeMinutes = 15;
    c.codeMaxAttempts = 5;
    return c;
}

const char* authMessage(AuthResult r) {
    switch (r) {
        case AuthResult::Ok: return "OK";
        case AuthResult::NotUniversityEmail: return "Please use your university email address.";
        case AuthResult::IdNotListed: return "That ID is not on the university's list.";
        case AuthResult::EmailIdMismatch: return "That email does not match the university record for this ID.";
        case AuthResult::AlreadyRegistered: return "An account already exists for this email.";
        case AuthResult::WeakPassword: return "Password must be 8 to 128 characters.";
        case AuthResult::BadCode:
            return "That code is not correct, or the password differs from the one you chose. "
                   "If someone else registered your email, simply register again.";
        case AuthResult::CodeExpired: return "The verification code has expired. Please register again to get a new code.";
        case AuthResult::BadCredentials: return "Wrong login or password.";
        case AuthResult::Locked: return "Too many failed attempts. Please wait a little and try again.";
        case AuthResult::NotVerified: return "Please verify your email first.";
        case AuthResult::InvalidInput: return "Invalid input.";
        case AuthResult::CryptoError: return "Internal error.";
        case AuthResult::NoUniversityEmail:
            return "You have no university email. Ask the cafeteria office to create your account.";
        case AuthResult::NotEligible: return "That ID is not a university staff member without a university email.";
        case AuthResult::CodeRecentlySent:
            return "We sent you a code less than a minute ago. Use that code with the password you chose then, "
                   "or wait a minute and try again.";
    }
    return "Unknown error.";
}

static const std::string& dummyHash();

void authInit(AuthState& a, Clock* clock, const AuthConfig& cfg) {
    dummyHash();  // made now, once, not under the server lock at the first login
    ulInit(a.users);
    uniInit(a.uni);
    a.sessions.head = nullptr;
    a.sessions.count = 0;
    a.cfg = cfg;
    a.clock = clock;
    ttInit(a.throttle, THROTTLE_ENTRIES);
    cryptoInit();
}

static void clearSessions(SessionList& s) {
    Session* cur = s.head;
    while (cur != nullptr) {
        Session* next = cur->next;
        delete cur;
        cur = next;
    }
    s.head = nullptr;
    s.count = 0;
}

void authFree(AuthState& a) {
    ulClear(a.users);
    uniClear(a.uni);
    clearSessions(a.sessions);
    ttFree(a.throttle);
}

// The checks registerStart makes before it hashes anything.
static AuthResult registerChecks(AuthState& a, const std::string& email, const std::string& universityId,
                                 const std::string& password, UniEntry*& entry, User*& u) {
    u = nullptr;
    entry = validUniversityId(universityId) ? uniFindById(a.uni, universityId) : nullptr;
    // Staff without a university email will type a personal one: tell them where to go
    // before the domain check, whatever they typed.
    if (entry != nullptr && entry->email.empty()) return AuthResult::NoUniversityEmail;
    if (a.cfg.emailDomain.empty() || !validEmail(email) || emailDomain(email) != toLower(a.cfg.emailDomain))
        return AuthResult::NotUniversityEmail;
    if (entry == nullptr) return AuthResult::IdNotListed;
    if (entry->email != email) return AuthResult::EmailIdMismatch;
    if (!validPassword(password)) return AuthResult::WeakPassword;

    u = ulFind(a.users, email);
    if (u != nullptr && u->verified) return AuthResult::AlreadyRegistered;
    // One code a minute per email: repeating the request cannot flood an inbox or keep
    // replacing the pending password.
    if (u != nullptr && u->lastCodeSent != 0 && a.clock->now() - u->lastCodeSent < CODE_RESEND_SECONDS)
        return AuthResult::CodeRecentlySent;
    return AuthResult::Ok;
}

AuthResult registerCheck(AuthState& a, const std::string& emailIn, const std::string& universityId,
                         const std::string& password) {
    UniEntry* entry;
    User* u;
    return registerChecks(a, toLower(emailIn), universityId, password, entry, u);
}

bool makeRegisterHashes(const std::string& password, RegisterHashes& h) {
    h.code = randomDigits(6);
    h.passwordHash = hashPassword(password);
    h.codeHash = hashPassword(h.code);
    return !h.passwordHash.empty() && !h.codeHash.empty();
}

AuthResult registerStart(AuthState& a, const std::string& emailIn, const std::string& universityId,
                         const std::string& password, NotificationList& out, const RegisterHashes* pre) {
    std::string email = toLower(emailIn);
    UniEntry* entry;
    User* u;
    AuthResult r = registerChecks(a, email, universityId, password, entry, u);
    if (r != AuthResult::Ok) return r;

    RegisterHashes made;
    if (pre == nullptr) {
        if (!makeRegisterHashes(password, made)) return AuthResult::CryptoError;
        pre = &made;
    }
    time_t now = a.clock->now();
    if (u == nullptr) u = ulAppend(a.users);
    u->login = email;
    u->universityId = entry->id;
    u->role = entry->role;
    u->name = entry->name;
    u->department = entry->department;
    u->passwordHash = pre->passwordHash;
    u->verified = false;
    u->codeHash = pre->codeHash;
    u->codeExpires = now + (time_t)a.cfg.codeMinutes * 60;
    u->codeAttempts = 0;
    u->lastCodeSent = now;

    nlAppend(out, NotifType::VerificationCode, email, "Your cafeteria verification code",
             "Your verification code is " + pre->code + ". It expires in " + std::to_string(a.cfg.codeMinutes) +
                 " minutes.\nIf you did not try to register, you can ignore this email.",
             0);
    return AuthResult::Ok;
}

AuthResult registerVerify(AuthState& a, const std::string& emailIn, const std::string& code,
                          const std::string& password) {
    User* u = ulFind(a.users, toLower(emailIn));
    if (u == nullptr) return AuthResult::BadCode;
    if (u->verified) return AuthResult::AlreadyRegistered;
    if (u->codeHash.empty() || a.clock->now() >= u->codeExpires || u->codeAttempts >= a.cfg.codeMaxAttempts)
        return AuthResult::CodeExpired;
    if (code.size() != 6 || password.size() > (size_t)MAX_PASSWORD_LEN || !verifyPassword(u->codeHash, code) ||
        !verifyPassword(u->passwordHash, password)) {
        u->codeAttempts++;
        return AuthResult::BadCode;
    }
    u->verified = true;
    u->codeHash.clear();
    u->codeAttempts = 0;
    return AuthResult::Ok;
}

// Unlinks and frees the session after `prev` (or the head when prev is null).
static void removeAfter(SessionList& list, Session* prev, Session* cur) {
    if (prev == nullptr) list.head = cur->next;
    else prev->next = cur->next;
    delete cur;
    list.count--;
}

// More than MAX_SESSIONS_PER_USER sessions for one person: sign out the oldest.
// New sessions go in at the head, so the oldest is the last one in the list.
static void capSessions(SessionList& list, const std::string& login) {
    int n = 0;
    Session *oldest = nullptr, *oldestPrev = nullptr, *prev = nullptr;
    for (Session* s = list.head; s != nullptr; prev = s, s = s->next) {
        if (s->login != login) continue;
        n++;
        oldest = s;
        oldestPrev = prev;
    }
    if (n > MAX_SESSIONS_PER_USER) removeAfter(list, oldestPrev, oldest);
}

// Unknown names are checked against this, so a reply takes as long whether or
// not the name has an account. Made once, on first use.
static const std::string& dummyHash() {
    static const std::string h = hashPassword("no account has this password");
    return h;
}

// Waits for the three kinds of throttle entry (see auth.h).
static long long pairWait(const AuthState& a, int failures) {
    return backoffSeconds(failures, a.cfg.lockoutFailures, (long long)a.cfg.lockoutMinutes * 60);
}
static long long addressWait(const AuthState& a, int failures) {
    return backoffSeconds(failures, ADDRESS_FREE_FACTOR * a.cfg.lockoutFailures, (long long)a.cfg.lockoutMinutes * 60);
}
static long long accountWait(const AuthState& a, int failures) {
    return backoffSeconds(failures, ACCOUNT_FREE_FACTOR * a.cfg.lockoutFailures, ACCOUNT_MAX_WAIT_SECONDS);
}

static bool knownAddress(const User* u, const std::string& address) {
    if (address.empty()) return false;
    for (int i = 0; i < KNOWN_ADDRESSES; i++)
        if (u->knownAddresses[i] == address) return true;
    return false;
}

// Remembers the address, replacing the oldest of the KNOWN_ADDRESSES when all are used.
static void rememberAddress(User* u, const std::string& address) {
    if (address.empty() || knownAddress(u, address)) return;
    u->knownAddresses[u->knownNext] = address;
    u->knownNext = (u->knownNext + 1) % KNOWN_ADDRESSES;
}

AuthResult loginBegin(AuthState& a, const std::string& loginIn, const std::string& password, bool staffPortal,
                      LoginTicket& t, const std::string& ip) {
    t.login.clear();
    t.hash = dummyHash();
    t.ipKey.clear();
    t.pairKey.clear();
    const std::string address = addressKey(ip);  // an IPv6 network counts as one address
    t.address = address;
    if (loginIn.empty() || loginIn.size() > (size_t)MAX_EMAIL_LEN || password.size() > (size_t)MAX_PASSWORD_LEN)
        return AuthResult::BadCredentials;
    const std::string name = toLower(loginIn);
    time_t now = a.clock->now();
    ThrottleEntry* byAddress = ttGet(a.throttle, "ip " + address, now);
    ThrottleEntry* byPair = ttGet(a.throttle, "pair " + name + " " + address, now, byAddress);
    User* u = ulFind(a.users, name);
    if (u != nullptr && (u->role == Role::Staff) != staffPortal) u = nullptr;  // dummy check, then refused
    // The account-wide wait does not hold up an address this account signed in from
    // before, and attempts from there do not add to it.
    bool accountWide = u != nullptr && !knownAddress(u, address);
    if (now < byAddress->until || now < byPair->until || (accountWide && now < u->lockedUntil))
        return AuthResult::Locked;

    // Counted as a failure before the check: guesses sent at the same time cannot
    // all be checked before the first one is counted. A right password takes it back.
    // Unknown names are counted too, so the replies do not tell which names exist.
    byAddress->failures++;
    byAddress->until = now + (time_t)addressWait(a, byAddress->failures);
    byPair->failures++;
    byPair->until = now + (time_t)pairWait(a, byPair->failures);
    t.ipKey = byAddress->key;
    t.pairKey = byPair->key;
    if (u == nullptr) return AuthResult::Ok;
    if (accountWide) {
        u->failedLogins++;
        u->lockedUntil = now + (time_t)accountWait(a, u->failedLogins);
    }
    t.login = u->login;
    t.hash = u->passwordHash;
    return AuthResult::Ok;
}

AuthResult loginFinish(AuthState& a, const LoginTicket& t, bool passwordOk, std::string& tokenOut) {
    tokenOut.clear();
    if (t.login.empty()) return AuthResult::BadCredentials;
    // Found again by name: the account may have changed while the lock was free.
    User* u = ulFind(a.users, t.login);
    if (u == nullptr || u->passwordHash != t.hash || !passwordOk) return AuthResult::BadCredentials;

    // The right password: this attempt was not a failure after all.
    ttRemove(a.throttle, t.pairKey);
    ThrottleEntry* byAddress = ttFind(a.throttle, t.ipKey);
    if (byAddress != nullptr && byAddress->failures > 0) byAddress->failures--;
    u->failedLogins = 0;
    u->lockedUntil = 0;
    if (!u->verified) return AuthResult::NotVerified;
    rememberAddress(u, t.address);

    time_t now = a.clock->now();
    Session* s = new Session;
    s->token = randomToken(32);
    s->login = u->login;
    s->role = u->role;
    s->expiresAt = now + (time_t)a.cfg.sessionMinutes * 60;
    s->next = a.sessions.head;  // insert at head: O(1)
    a.sessions.head = s;
    a.sessions.count++;
    tokenOut = s->token;
    capSessions(a.sessions, u->login);
    return AuthResult::Ok;
}

// The one-call form (tests and tools); the server uses the three steps above.
AuthResult login(AuthState& a, const std::string& loginIn, const std::string& password, bool staffPortal,
                 std::string& tokenOut, const std::string& ip) {
    tokenOut.clear();
    LoginTicket t;
    AuthResult r = loginBegin(a, loginIn, password, staffPortal, t, ip);
    if (r != AuthResult::Ok) return r;
    return loginFinish(a, t, verifyPassword(t.hash, password), tokenOut);
}

Session* sessionGet(AuthState& a, const std::string& token) {
    if (token.size() != 64) return nullptr;
    time_t now = a.clock->now();
    Session* prev = nullptr;
    for (Session* s = a.sessions.head; s != nullptr; prev = s, s = s->next) {
        if (constantTimeEquals(s->token, token)) {
            if (now >= s->expiresAt) {
                removeAfter(a.sessions, prev, s);
                return nullptr;
            }
            return s;
        }
    }
    return nullptr;
}

void logout(AuthState& a, const std::string& token) {
    Session* prev = nullptr;
    for (Session* s = a.sessions.head; s != nullptr; prev = s, s = s->next) {
        if (s->token == token) {
            removeAfter(a.sessions, prev, s);
            return;
        }
    }
}

void sessionPruneExpired(AuthState& a) {
    time_t now = a.clock->now();
    Session* prev = nullptr;
    Session* s = a.sessions.head;
    while (s != nullptr) {
        Session* next = s->next;
        if (now >= s->expiresAt) removeAfter(a.sessions, prev, s);
        else prev = s;
        s = next;
    }
}

AuthResult addPerson(AuthState& a, const std::string& universityId, const std::string& emailIn,
                     const std::string& password) {
    std::string email = toLower(emailIn);
    if (!validEmail(email)) return AuthResult::InvalidInput;
    UniEntry* entry = uniFindById(a.uni, universityId);
    if (entry == nullptr) return AuthResult::IdNotListed;
    if (entry->role != Role::Employee || !entry->email.empty()) return AuthResult::NotEligible;
    if (!validPassword(password)) return AuthResult::WeakPassword;
    if (ulFind(a.users, email) != nullptr || uniFindByEmail(a.uni, email) != nullptr) return AuthResult::AlreadyRegistered;
    for (User* u = a.users.head; u != nullptr; u = u->next)
        if (u->universityId == universityId) return AuthResult::AlreadyRegistered;
    std::string hash = hashPassword(password);
    if (hash.empty()) return AuthResult::CryptoError;
    User* u = ulAppend(a.users);
    u->login = email;
    u->universityId = entry->id;
    u->role = Role::Employee;
    u->name = entry->name;
    u->department = entry->department;
    u->passwordHash = hash;
    u->verified = true;
    return AuthResult::Ok;
}

AuthResult addStaff(AuthState& a, const std::string& login, const std::string& name,
                    const std::string& password) {
    if (!validStaffLogin(login) || !validName(name)) return AuthResult::InvalidInput;
    if (!validPassword(password)) return AuthResult::WeakPassword;
    if (ulFind(a.users, login) != nullptr) return AuthResult::AlreadyRegistered;
    std::string hash = hashPassword(password);
    if (hash.empty()) return AuthResult::CryptoError;
    User* u = ulAppend(a.users);
    u->login = login;
    u->role = Role::Staff;
    u->name = name;
    u->passwordHash = hash;
    u->verified = true;
    return AuthResult::Ok;
}

AuthResult changePassword(AuthState& a, const std::string& loginName, const std::string& current,
                          const std::string& next, const std::string& keepToken) {
    User* u = ulFind(a.users, loginName);
    if (u == nullptr || current.size() > (size_t)MAX_PASSWORD_LEN) return AuthResult::BadCredentials;
    time_t now = a.clock->now();
    // Only someone signed in as this account gets here, so its own entry is enough.
    ThrottleEntry* e = ttGet(a.throttle, "password " + loginName, now);
    if (now < e->until) return AuthResult::Locked;
    if (!verifyPassword(u->passwordHash, current)) {
        e->failures++;
        e->until = now + (time_t)pairWait(a, e->failures);
        return AuthResult::BadCredentials;
    }
    ttRemove(a.throttle, "password " + loginName);
    if (!validPassword(next) || next == current) return AuthResult::WeakPassword;
    std::string hash = hashPassword(next);
    if (hash.empty()) return AuthResult::CryptoError;
    u->passwordHash = hash;

    // Sign the account out everywhere else (linked-list removal).
    Session* prev = nullptr;
    Session* s = a.sessions.head;
    while (s != nullptr) {
        Session* following = s->next;
        if (s->login == loginName && s->token != keepToken) removeAfter(a.sessions, prev, s);
        else prev = s;
        s = following;
    }
    return AuthResult::Ok;
}
