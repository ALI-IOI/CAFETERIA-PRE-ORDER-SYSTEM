// Slowing down password guessing without locking anyone out.
//
// ThrottleTable: failure counts per key ("ip <address>", "pair <login> <address>"),
// each with the time before which the next attempt is refused. A fixed-size array
// allocated once; lookup is a linear search, O(capacity). When it is full, the
// entry seen least recently (preferring one that is no longer making anyone
// wait, never one seen in the same second) is reused.
//
// BucketTable: a token bucket per address, checked before a request may queue
// for password hashing, so one address cannot fill the hashing queue.
#pragma once
#include <ctime>
#include <string>

// Seconds to wait after `failures` failed attempts when the first freeFailures - 1
// are free: 0 below freeFailures, then 2, 4, 8 ... seconds, never more than capSeconds.
long long backoffSeconds(int failures, int freeFailures, long long capSeconds);

// The part of a client address the throttles count by: an IPv4 address as it is,
// an IPv6 address by its /64 network (one home or phone usually holds a whole /64,
// so changing the last 64 bits must not reset the count).
std::string addressKey(const std::string& address);

struct ThrottleEntry {
    std::string key;
    int failures;
    time_t until;     // attempts before this time are refused
    time_t lastSeen;
};

struct ThrottleTable {
    ThrottleEntry* slots;  // `capacity` entries, allocated with new[]
    int capacity;
    int count;
    ThrottleTable() = default;
    ThrottleTable(const ThrottleTable&) = delete;  // owns `slots`
    ThrottleTable& operator=(const ThrottleTable&) = delete;
};

void ttInit(ThrottleTable& t, int capacity);
void ttFree(ThrottleTable& t);
ThrottleEntry* ttFind(ThrottleTable& t, const std::string& key);  // nullptr when absent
// Finds the entry or makes a zeroed one; either way lastSeen becomes `now`.
// `keep` (an entry the caller still holds) is never reused for the new one.
// The table must have room for at least two entries.
ThrottleEntry* ttGet(ThrottleTable& t, const std::string& key, time_t now, const ThrottleEntry* keep = nullptr);
void ttRemove(ThrottleTable& t, const std::string& key);

struct Bucket {
    std::string key;
    double tokens;
    long long lastMs;
};

struct BucketTable {
    Bucket* slots;  // `capacity` entries, allocated with new[]
    int capacity;
    int count;
    double burst;      // tokens a full bucket holds
    double perSecond;  // tokens added back each second
    BucketTable() = default;
    BucketTable(const BucketTable&) = delete;  // owns `slots`
    BucketTable& operator=(const BucketTable&) = delete;
};

void btInit(BucketTable& b, int capacity, double burst, double perSecond);
void btFree(BucketTable& b);
// Takes one token from the key's bucket; false (refuse the request) when it is empty.
// nowMs is a steady clock in milliseconds. When the table is full, the bucket
// used least recently is reused.
bool btTake(BucketTable& b, const std::string& key, long long nowMs);
