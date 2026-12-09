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
