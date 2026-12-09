// The cafeteria's own computers (config/staff_computers.txt): while the list has
// entries, only these addresses can reach the staff terminal; everyone else gets
// the same answer as a page that does not exist. Kept in a fixed array.
#pragma once
#include <string>

const int MAX_STAFF_COMPUTERS = 16;  // [CONFIRM] enough for the counter PCs

struct StaffComputers {
    std::string addr[MAX_STAFF_COMPUTERS];  // lower-case IPv4 or IPv6 addresses
    int count;
};

void staffComputersInit(StaffComputers& sc);

// One address per line; '#' lines and blank lines skipped. Missing file = empty
// list. A malformed address or more than MAX_STAFF_COMPUTERS entries -> false,
// err = "<path> line <n>: <reason>".
bool staffComputersLoad(StaffComputers& sc, const std::string& path, std::string& err);

// Empty list -> this computer only (127.0.0.1, ::1). Otherwise exact match; "::ffff:a.b.c.d" (an IPv4 address
// seen through an IPv6 socket) also matches "a.b.c.d".
bool staffComputerAllowed(const StaffComputers& sc, const std::string& remoteAddr);

// For --behind-https: there every request reaches the server from the proxy on
// this computer, so the empty-list default would open the staff terminal to
// everyone. False, with err saying what to do, while the list is empty.
bool staffComputersReadyBehindProxy(const StaffComputers& sc, std::string& err);

// True when any segment of the path is "staff" as Windows reads it: case is
// ignored, '/' and '\' both separate segments, trailing dots and spaces are
// dropped and a ':' starts a stream name ("/staff/login.html", "/STAFF/portal.html",
// "/api/staff", "/x/../staff/login.html", "/staff./login.html",
// "/staff::$INDEX_ALLOCATION/login.html").
bool isStaffPath(const std::string& path);
