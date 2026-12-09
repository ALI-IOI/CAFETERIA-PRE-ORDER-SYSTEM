// Reservations: a singly linked list with head and tail pointers
// (proposal section 7). Insert at tail is O(1); search/delete are O(n).
#pragma once
#include <ctime>
#include <string>

enum class ResStatus { Reserved, Ready, Collected, Cancelled, Expired };

struct Reservation {
    int id;
    std::string user;      // login (university email) of the person who reserved
    int itemIndex;         // index into the menu array
    int quantity;
    time_t reservedAt;
    ResStatus status;
    time_t readyAt;        // 0 until staff mark it ready
    time_t lastNoticeAt;   // time of the last ready/reminder email
    time_t expiresAt;      // fixed when marked ready: readyAt + freshness window (D7)
    int reminderMinutes;   // fixed when marked ready: reminder interval (D7)
    int day;               // YYYYMMDD the reservation belongs to
    int token;             // order token of that day, shared by every dish of one order (0 = none)
    int priceTaka;         // price of one portion when it was reserved (what is paid at the counter)
    std::string coupon;    // coupon code used for the order, or ""
    int discountTaka;      // this dish's share of the order's coupon discount
    Reservation* next;
};

struct ReservationList {
    Reservation* head;
    Reservation* tail;
    int size;
    int nextId;
    ReservationList() = default;
    ReservationList(const ReservationList&) = delete;  // owns its nodes: a copy would free them twice
    ReservationList& operator=(const ReservationList&) = delete;
};

void rlInit(ReservationList& list);

// Creates a node with the next ID and status Reserved, links it at the tail. O(1).
Reservation* rlAppend(ReservationList& list, const std::string& user, int itemIndex,
                      int quantity, time_t at, int day);

// Links an already-filled node at the tail (used when loading from file). O(1).
void rlAppendNode(ReservationList& list, Reservation* node);

Reservation* rlFindById(const ReservationList& list, int id);

// Unlinks the node without freeing it (so it can be moved to another list).
// Returns nullptr when the ID is not in the list.
Reservation* rlUnlink(ReservationList& list, int id);

// Unlinks the node after `prev` (the head when prev is nullptr) without freeing
// it. O(1): for walks that keep the previous node. nullptr when there is none.
Reservation* rlUnlinkAfter(ReservationList& list, Reservation* prev);

// Unlinks and frees the node. Returns false when the ID is not in the list.
bool rlDelete(ReservationList& list, int id);

// Frees every node.
void rlClear(ReservationList& list);

// Merge sort on the linked list itself (O(n log n), no extra array): newest
// day first, then latest reservation time, then highest ID. Fixes the tail
// pointer afterwards. Used for a person's order history.
void rlSortNewestFirst(ReservationList& list);

const char* statusName(ResStatus s);
bool statusFromName(const std::string& name, ResStatus& out);

// "R-0042" style code shown to users.
std::string resCode(int id);
