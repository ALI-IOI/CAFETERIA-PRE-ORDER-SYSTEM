// Login throttling (per address and per account + address, with a growing wait)
// and the per-address token bucket in front of the password-hashing routes.
#include "testing.h"
#include "auth/auth.h"
#include "auth/throttle.h"
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace {
struct ThrottleFixture {
    FakeClock clock;
    AuthState auth;
    NotificationList out;
    ThrottleFixture() {
        clock.set(2026, 10, 23, 9, 0, 0);
        AuthConfig cfg = authDefaults();
        cfg.emailDomain = "uni.example";
        authInit(auth, &clock, cfg);
        fs::path dir = fs::temp_directory_path() / "cafeteria_tests";
        fs::create_directories(dir);
        std::string path = (dir / "throttle_uni.csv").string();
        {
            std::ofstream o(path);
            o << "id,email,role,name,department\n1000000000000030,orpheus@uni.example,student,Odysseus Ithaca,CSE\n";
        }
        std::string err;
        CHECK(uniLoadCsv(auth.uni, path, err));
        nlInit(out);
        CHECK_EQ(registerStart(auth, "orpheus@uni.example", "1000000000000030", "studentpass1", out), AuthResult::Ok);
        std::string body = out.tail->body;
        std::string code = body.substr(body.find("code is ") + 8, 6);
        CHECK_EQ(registerVerify(auth, "orpheus@uni.example", code, "studentpass1"), AuthResult::Ok);
    }
    ~ThrottleFixture() {
        nlClear(out);
        authFree(auth);
    }
    AuthResult tryLogin(const char* password, const char* ip, const char* who = "orpheus@uni.example") {
        std::string token;
        return login(auth, who, password, false, token, ip);
    }
};
}  // namespace

TEST(backoff_is_free_then_doubles_up_to_the_cap) {
    CHECK_EQ(backoffSeconds(0, 5, 900), 0LL);
    CHECK_EQ(backoffSeconds(4, 5, 900), 0LL);
    CHECK_EQ(backoffSeconds(5, 5, 900), 2LL);
    CHECK_EQ(backoffSeconds(6, 5, 900), 4LL);
    CHECK_EQ(backoffSeconds(7, 5, 900), 8LL);
    CHECK_EQ(backoffSeconds(14, 5, 900), 900LL);    // 2^10 = 1024 is past the cap
    CHECK_EQ(backoffSeconds(5000, 5, 900), 900LL);  // no overflow however many
}

TEST(throttle_same_address_waits_grow_and_expire) {
    ThrottleFixture f;
    for (int i = 0; i < 5; i++) CHECK_EQ(f.tryLogin("wrongpass", "10.0.0.66"), AuthResult::BadCredentials);
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.66"), AuthResult::Locked);  // must wait 2 s
    f.clock.t += 2;
    CHECK_EQ(f.tryLogin("wrongpass", "10.0.0.66"), AuthResult::BadCredentials);  // 6th failure: wait 4 s
    f.clock.t += 3;
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.66"), AuthResult::Locked);
    f.clock.t += 1;
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.66"), AuthResult::Ok);
    // a right password clears this address's count for the account
    for (int i = 0; i < 4; i++) CHECK_EQ(f.tryLogin("wrongpass", "10.0.0.66"), AuthResult::BadCredentials);
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.66"), AuthResult::Ok);
}

TEST(throttle_third_party_cannot_lock_out_the_owner) {
    ThrottleFixture f;
    // An attacker keeps guessing from one address, waiting out every delay.
    int refused = 0;
    for (int i = 0; i < 40; i++) {
        AuthResult r = f.tryLogin("guess", "203.0.113.9");
        if (r == AuthResult::Locked) refused++;
        f.clock.t += 30;
    }
    CHECK(refused > 0);  // the attacker is slowed down
    // The owner, from their own address, waits at most a minute.
    AuthResult first = f.tryLogin("studentpass1", "10.0.0.7");
    if (first == AuthResult::Locked) {
        f.clock.t += ACCOUNT_MAX_WAIT_SECONDS;
        first = f.tryLogin("studentpass1", "10.0.0.7");
    }
    CHECK_EQ(first, AuthResult::Ok);
}

TEST(throttle_known_address_is_not_held_by_the_account_wide_wait) {
    ThrottleFixture f;
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.7"), AuthResult::Ok);  // the owner's usual computer
    // Guesses from many addresses, each waiting out the account-wide wait, so the
    // account is always held when the next one arrives.
    for (int i = 0; i < 20; i++) {
        std::string ip = "203.0.113." + std::to_string(i + 1);
        CHECK_EQ(f.tryLogin("guess", ip.c_str()), AuthResult::BadCredentials);
        f.clock.t += ACCOUNT_MAX_WAIT_SECONDS;
    }
    f.clock.t -= ACCOUNT_MAX_WAIT_SECONDS;  // right after the last guess
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.8"), AuthResult::Locked);  // a new address is still held
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.7"), AuthResult::Ok);      // the owner's address is not
}

TEST(throttle_account_remembers_only_a_few_addresses) {
    ThrottleFixture f;
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.1"), AuthResult::Ok);
    for (int i = 0; i < KNOWN_ADDRESSES; i++) {
        std::string ip = "10.0.1." + std::to_string(i);
        CHECK_EQ(f.tryLogin("studentpass1", ip.c_str()), AuthResult::Ok);
    }
    for (int i = 0; i < 20; i++) {
        std::string ip = "203.0.113." + std::to_string(i + 1);
        CHECK_EQ(f.tryLogin("guess", ip.c_str()), AuthResult::BadCredentials);
        f.clock.t += ACCOUNT_MAX_WAIT_SECONDS;
    }
    f.clock.t -= ACCOUNT_MAX_WAIT_SECONDS;
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.1"), AuthResult::Locked);  // pushed out by newer ones
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.1.0"), AuthResult::Ok);
}

TEST(throttle_wait_never_longer_than_the_cap) {
    ThrottleFixture f;
    const long long cap = (long long)f.auth.cfg.lockoutMinutes * 60;
    for (int i = 0; i < 30; i++) {
        AuthResult r = f.tryLogin("guess", "203.0.113.9", "nobody@uni.example");
        if (r == AuthResult::Locked) {
            f.clock.t += cap;
            CHECK_EQ(f.tryLogin("guess", "203.0.113.9", "nobody@uni.example"), AuthResult::BadCredentials);
        }
    }
}

TEST(throttle_one_address_guessing_many_accounts_is_slowed) {
    ThrottleFixture f;
    int locked = 0;
    for (int i = 0; i < 40; i++) {
        std::string who = "user" + std::to_string(i) + "@uni.example";
        if (f.tryLogin("guess", "198.51.100.4", who.c_str()) == AuthResult::Locked) locked++;
    }
    CHECK(locked > 0);
    CHECK_EQ(f.tryLogin("studentpass1", "10.0.0.7"), AuthResult::Ok);  // other addresses are not affected
}

TEST(address_key_groups_ipv6_by_its_64_network) {
    CHECK_EQ(addressKey("10.0.0.1"), std::string("10.0.0.1"));
    CHECK_EQ(addressKey("2001:db8:1:2::1"), addressKey("2001:DB8:1:2:aaaa:bbbb:cccc:dddd"));
    CHECK_EQ(addressKey("2001:db8:1:2::1"), addressKey("2001:0db8:0001:0002:0:0:0:9"));
    CHECK_EQ(addressKey("2001:db8:1:2::1"), addressKey("2001:db8:1:2::1%eth0"));
    CHECK(addressKey("2001:db8:1:2::1") != addressKey("2001:db8:1:3::1"));
    CHECK_EQ(addressKey("2001:db8::1"), addressKey("2001:db8:0:0:ffff::"));
    CHECK_EQ(addressKey("::ffff:10.0.0.1"), std::string("10.0.0.1"));  // IPv4 written as IPv6
    CHECK_EQ(addressKey("not:an:address:at:all"), std::string("not:an:address:at:all"));
}

TEST(throttle_counts_an_ipv6_network_as_one_address) {
    ThrottleFixture f;
    // Each guess from a different address in one /64, at a different account.
    int locked = 0;
    for (int i = 0; i < 40; i++) {
        std::string who = "user" + std::to_string(i) + "@uni.example";
        std::string ip = "2001:db8:1:2::" + std::to_string(i + 1);
        if (f.tryLogin("guess", ip.c_str(), who.c_str()) == AuthResult::Locked) locked++;
    }
    CHECK(locked > 0);
    CHECK_EQ(f.tryLogin("studentpass1", "2001:db8:1:3::1"), AuthResult::Ok);  // the next network is not affected
}

TEST(throttle_table_reuses_the_stalest_entry_when_full) {
    ThrottleTable t;
    ttInit(t, 3);
    ttGet(t, "a", 100)->failures = 1;
    ttGet(t, "b", 101)->failures = 2;
    ttGet(t, "c", 102)->failures = 3;
    ThrottleEntry* d = ttGet(t, "d", 103);  // full: "a" (oldest) is replaced
    CHECK_EQ(d->failures, 0);
    CHECK(ttFind(t, "a") == nullptr);
    CHECK_EQ(ttFind(t, "b")->failures, 2);
    CHECK_EQ(t.count, 3);
    ttRemove(t, "b");
    CHECK(ttFind(t, "b") == nullptr);
    CHECK_EQ(t.count, 2);
    ttFree(t);
}

TEST(throttle_full_table_keeps_address_and_pair_entries_apart) {
    ThrottleFixture f;
    time_t now = f.auth.clock->now();
    for (int i = 0; i < THROTTLE_ENTRIES; i++) ttGet(f.auth.throttle, "filler " + std::to_string(i), now);
    LoginTicket t;
    CHECK_EQ(loginBegin(f.auth, "orpheus@uni.example", "guess", false, t, "10.0.0.66"), AuthResult::Ok);
    CHECK(t.ipKey != t.pairKey);
    ThrottleEntry* byAddress = ttFind(f.auth.throttle, t.ipKey);
    ThrottleEntry* byPair = ttFind(f.auth.throttle, t.pairKey);
    CHECK(byAddress != nullptr && byPair != nullptr && byAddress != byPair);
    CHECK(byAddress != nullptr && byAddress->failures == 1);
}

TEST(flood_bucket_refuses_after_the_burst_and_refills) {
    BucketTable b;
    btInit(b, 8, 3, 1.0);  // 3 at once, then one a second
    CHECK(btTake(b, "10.0.0.1", 0));
    CHECK(btTake(b, "10.0.0.1", 0));
    CHECK(btTake(b, "10.0.0.1", 0));
    CHECK(!btTake(b, "10.0.0.1", 10));
    CHECK(btTake(b, "10.0.0.2", 10));  // each address has its own bucket
    CHECK(btTake(b, "10.0.0.1", 1010));
    CHECK(!btTake(b, "10.0.0.1", 1020));
    CHECK(btTake(b, "10.0.0.1", 60000));
    CHECK(btTake(b, "10.0.0.1", 60000));
    CHECK(btTake(b, "10.0.0.1", 60000));  // refills to the burst, never past it
    CHECK(!btTake(b, "10.0.0.1", 60000));
    btFree(b);
}
