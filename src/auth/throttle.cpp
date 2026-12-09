#include "auth/throttle.h"

long long backoffSeconds(int failures, int freeFailures, long long capSeconds) {
    if (failures < freeFailures) return 0;
    long long wait = 2;
    for (int i = freeFailures; i < failures && wait < capSeconds; i++) wait *= 2;
    return wait < capSeconds ? wait : capSeconds;
}

void ttInit(ThrottleTable& t, int capacity) {
    t.slots = new ThrottleEntry[capacity];
    t.capacity = capacity;
    t.count = 0;
}

void ttFree(ThrottleTable& t) {
    delete[] t.slots;
    t.slots = nullptr;
    t.capacity = 0;
    t.count = 0;
}

static int ttIndex(const ThrottleTable& t, const std::string& key) {
    for (int i = 0; i < t.count; i++)
        if (t.slots[i].key == key) return i;
    return -1;
}

ThrottleEntry* ttFind(ThrottleTable& t, const std::string& key) {
    int i = ttIndex(t, key);
    return i < 0 ? nullptr : &t.slots[i];
}

// Reads one IPv6 group (1 to 4 hex digits); false when it is not one.
static bool hexGroup(const std::string& s, size_t from, size_t to, int& out) {
    if (to <= from || to - from > 4) return false;
    out = 0;
    for (size_t i = from; i < to; i++) {
        char c = s[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        out = out * 16 + d;
    }
    return true;
}

// Reads the groups of `s` between from and to ("a:b:c"), at most `room` of them.
static bool hexGroups(const std::string& s, size_t from, size_t to, int* groups, int room, int& n) {
    n = 0;
    if (from == to) return true;
    size_t start = from;
    for (size_t i = from; i <= to; i++) {
        if (i < to && s[i] != ':') continue;
        if (n == room || !hexGroup(s, start, i, groups[n])) return false;
        n++;
        start = i + 1;
    }
    return true;
}

std::string addressKey(const std::string& address) {
    if (address.find(':') == std::string::npos) return address;  // IPv4
    std::string a = address.substr(0, address.find('%'));      // drop a zone ("%eth0")
    std::string lower;
    for (char c : a) lower += (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (lower.rfind("::ffff:", 0) == 0 && lower.find('.') != std::string::npos) return lower.substr(7);
    if (lower.find('.') != std::string::npos) return address;

    int groups[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    size_t gap = lower.find("::");
    if (gap == std::string::npos) {
        int n;
        if (!hexGroups(lower, 0, lower.size(), groups, 8, n) || n != 8) return address;
    } else {
        if (lower.find("::", gap + 1) != std::string::npos) return address;
        int head[8], tail[8], nh, nt;
        if (!hexGroups(lower, 0, gap, head, 7, nh) || !hexGroups(lower, gap + 2, lower.size(), tail, 7, nt) ||
            nh + nt > 7)
            return address;
        for (int i = 0; i < nh; i++) groups[i] = head[i];
        for (int i = 0; i < nt; i++) groups[8 - nt + i] = tail[i];
    }
    const char* hex = "0123456789abcdef";
    std::string key;
    for (int i = 0; i < 4; i++) {
        std::string g;
        int v = groups[i];
        do {
            g.insert(g.begin(), hex[v % 16]);
            v /= 16;
        } while (v > 0);
        key += g + ":";
    }
    return key + ":/64";
}

ThrottleEntry* ttGet(ThrottleTable& t, const std::string& key, time_t now, const ThrottleEntry* keep) {
    int i = ttIndex(t, key);
    if (i < 0) {
        if (t.count < t.capacity) {
            i = t.count++;
        } else {
            // Full: reuse the stalest entry, preferring one that no longer makes anyone
            // wait. Entries seen this second are skipped: the caller may still hold one.
            for (int k = 0; k < t.capacity; k++) {
                if (t.slots[k].lastSeen >= now || &t.slots[k] == keep) continue;
                if (i < 0) {
                    i = k;
                    continue;
                }
                bool kFree = t.slots[k].until <= now, iFree = t.slots[i].until <= now;
                if ((kFree && !iFree) || (kFree == iFree && t.slots[k].lastSeen < t.slots[i].lastSeen)) i = k;
            }
            if (i < 0) i = &t.slots[0] == keep ? 1 : 0;  // every entry was seen this very second
        }
        t.slots[i].key = key;
        t.slots[i].failures = 0;
        t.slots[i].until = 0;
    }
    t.slots[i].lastSeen = now;
    return &t.slots[i];
}

void ttRemove(ThrottleTable& t, const std::string& key) {
    int i = ttIndex(t, key);
    if (i < 0) return;
    t.slots[i] = t.slots[t.count - 1];  // order does not matter: move the last one into the gap
    t.count--;
}

void btInit(BucketTable& b, int capacity, double burst, double perSecond) {
    b.slots = new Bucket[capacity];
    b.capacity = capacity;
    b.count = 0;
    b.burst = burst;
    b.perSecond = perSecond;
}

void btFree(BucketTable& b) {
    delete[] b.slots;
    b.slots = nullptr;
    b.capacity = 0;
    b.count = 0;
}

bool btTake(BucketTable& b, const std::string& key, long long nowMs) {
    int i = 0;
    while (i < b.count && b.slots[i].key != key) i++;
    if (i == b.count) {
        if (b.count < b.capacity) {
            b.count++;
        } else {
            i = 0;
            for (int k = 1; k < b.capacity; k++)
                if (b.slots[k].lastMs < b.slots[i].lastMs) i = k;
        }
        b.slots[i].key = key;
        b.slots[i].tokens = b.burst;
        b.slots[i].lastMs = nowMs;
    }
    Bucket& s = b.slots[i];
    if (nowMs > s.lastMs) {
        s.tokens += (double)(nowMs - s.lastMs) / 1000.0 * b.perSecond;
        if (s.tokens > b.burst) s.tokens = b.burst;
        s.lastMs = nowMs;
    }
    if (s.tokens < 1.0) return false;
    s.tokens -= 1.0;
    return true;
}
