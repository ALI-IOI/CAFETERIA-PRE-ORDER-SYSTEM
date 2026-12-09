#include "core/cafeteria.h"

const char* resultMessage(Result r) {
    switch (r) {
        case Result::Ok: return "OK";
        case Result::BadItem: return "That item does not exist.";
        case Result::NotFresh: return "Packaged items are view-only and cannot be reserved.";
        case Result::BadQuantity: return "Quantity must be between 1 and the per-person limit.";
        case Result::CutoffPassed: return "The reservation cutoff time has passed for today.";
        case Result::SoldOut: return "Not enough portions left for that quantity.";
        case Result::UserLimit: return "You have reached the per-person limit for this item today.";
        case Result::QueueFull: return "Too many reservations for this item today.";
        case Result::NotFound: return "Reservation not found.";
        case Result::NotOwner: return "Reservation not found.";
        case Result::NotCancellable: return "Only reservations with status Reserved can be cancelled.";
        case Result::DeadlinePassed: return "The cancellation deadline has passed.";
        case Result::InvalidValue: return "That value is not allowed.";
        case Result::NothingToUndo: return "There is no staff action to undo.";
        case Result::UndoBlocked: return "The last action cannot be undone because later changes depend on it.";
        case Result::NotReady: return "Only reservations with status Ready can be marked collected.";
        case Result::WrongKind: return "That action does not apply to this kind of item.";
        case Result::NotSoldOut: return "Portions are still available - reserve instead of joining the waitlist.";
        case Result::AlreadyWaiting: return "You are already on the waitlist for this item.";
        case Result::WaitlistFull: return "The waitlist for this item is full.";
        case Result::NotWaiting: return "You are not on the waitlist for this item.";
        case Result::NotAvailable: return "That item is not available today.";
        case Result::MenuFull: return "The menu is full: all 32 places are used, removed items included.";
        case Result::ItemInUse:
            return "This item still has reservations or a waitlist. Switch it off now, and remove it once they are "
                   "collected.";
        case Result::NoSuchToken: return "No order today has that token.";
        case Result::TokenNotReady: return "None of that token's food is ready yet.";
        case Result::TokenDone: return "That token's food has already been handed over.";
        case Result::TeachersOnly: return "This dish is a teachers' special: only teachers can reserve it.";
        case Result::BadCoupon: return "That coupon code is not valid.";
        case Result::CouponNotToday: return "That coupon does not work today.";
        case Result::CouponNotForYou: return "That coupon is not for your group.";
        case Result::CouponUsedUp: return "That coupon has been used as many times as it can be.";
        case Result::CouponAlreadyUsed: return "You have already used that coupon today.";
        case Result::CouponExists: return "A coupon with that code already exists.";
        case Result::CouponsFull: return "There are too many coupons. Remove one you no longer need.";
    }
    return "Unknown error.";
}

void cafInit(Cafeteria& caf, Clock* clock, int cookingCapacity) {
    menuInit(caf.menu);
    rlInit(caf.reservations);
    for (int i = 0; i < MAX_MENU_ITEMS; i++) {
        qInit(caf.cooking[i], cookingCapacity);
        wqInit(caf.waitlists[i], cookingCapacity);
    }
    // Every reservation is in the reminder queue at most once, so this can hold all of them.
    qInit(caf.reminders, cookingCapacity * MAX_MENU_ITEMS);
    stInit(caf.history);
    rlInit(caf.archive);
    caf.settings = settingsDefaults();
    caf.clock = clock;
    caf.currentDay = dayKeyOf(clock->now());
    caf.cookingCapacity = cookingCapacity;
    caf.nextToken = 1;
    caf.couponCount = 0;
}

void cafFree(Cafeteria& caf) {
    for (int i = 0; i < MAX_MENU_ITEMS; i++) {
        qFree(caf.cooking[i]);
        wqFree(caf.waitlists[i]);
    }
    qFree(caf.reminders);
    rlClear(caf.reservations);
    rlClear(caf.archive);
}

bool beforeMinuteOfDay(const Cafeteria& caf, int minuteOfDay) {
    return secondOfDay(caf.clock->now()) < minuteOfDay * 60;
}

int userPortionsToday(const Cafeteria& caf, const std::string& user, int itemIndex) {
    int today = dayKeyOf(caf.clock->now());
    int total = 0;
    for (Reservation* r = caf.reservations.head; r != nullptr; r = r->next) {
        if (r->user == user && r->itemIndex == itemIndex && r->day == today &&
            r->status != ResStatus::Cancelled) {
            total += r->quantity;
        }
    }
    return total;
}

Result reserve(Cafeteria& caf, const std::string& user, int itemIndex, int quantity,
               NotificationList& out, Reservation** created, bool teacher) {
    return reserveWithNote(caf, user, itemIndex, quantity, out, created, "", teacher);
}

// The single-dish checks in order, with `heldExtra` / `takenExtra` /
// `entriesExtra` portions and queue entries already claimed by earlier lines
// of the same tray (all 0 for a single reservation).
static Result checkReserve(Cafeteria& caf, const std::string& user, int itemIndex, int quantity, int heldExtra,
                           int takenExtra, int entriesExtra, bool teacher) {
    MenuItem* item = menuAt(caf.menu, itemIndex);
    if (item == nullptr) return Result::BadItem;
    if (item->kind != ItemKind::Fresh) return Result::NotFresh;
    if (!item->available) return Result::NotAvailable;
    if (item->teachersOnly && !teacher) return Result::TeachersOnly;
    if (quantity < 1 || quantity > caf.settings.perUserLimit) return Result::BadQuantity;
    if (!beforeMinuteOfDay(caf, caf.settings.cutoffMinute)) return Result::CutoffPassed;
    if (quantity + takenExtra > menuRemaining(*item)) return Result::SoldOut;
    if (userPortionsToday(caf, user, itemIndex) + heldExtra + quantity > caf.settings.perUserLimit)
        return Result::UserLimit;
    if (caf.cooking[itemIndex].count + entriesExtra + 1 > caf.cooking[itemIndex].capacity) return Result::QueueFull;
    return Result::Ok;
}

// Books an already-checked line: node at the list tail, portions from the array,
// entry in the item's cooking queue, and the person leaves that item's waitlist.
static Reservation* bookChecked(Cafeteria& caf, const std::string& user, int itemIndex, int quantity, int token) {
    MenuItem* item = menuAt(caf.menu, itemIndex);
    time_t now = caf.clock->now();
    Reservation* r = rlAppend(caf.reservations, user, itemIndex, quantity, now, dayKeyOf(now));
    r->token = token;
    r->priceTaka = item->priceTaka;  // the price stays as it was when reserved
    item->reservedToday += quantity;
    qEnqueue(caf.cooking[itemIndex], r);
    // Reserving it yourself means you are no longer waiting for it (promotion
    // has already taken the entry off the front, so this only matters for a
    // direct reservation).
    leaveWaitlist(caf, user, itemIndex);
    return r;
}

// Checks, then books. No email.
static Result reserveCore(Cafeteria& caf, const std::string& user, int itemIndex, int quantity,
                          Reservation** created, bool teacher) {
    if (created) *created = nullptr;
    Result chk = checkReserve(caf, user, itemIndex, quantity, 0, 0, 0, teacher);
    if (chk != Result::Ok) return chk;
    Reservation* r = bookChecked(caf, user, itemIndex, quantity, caf.nextToken++);
    if (created) *created = r;
    return Result::Ok;
}

static std::string taka(int amount) {
    return "\xE0\xA7\xB3 " + std::to_string(amount);  // "৳ 120"
}

Result reserveBatch(Cafeteria& caf, const std::string& user, const TrayLine* lines, int n, NotificationList& out,
                    int& failedLine, int* createdIds, const OrderContext& ctx) {
    const bool teacher = ctx.role == "teacher";
    cafEnsureToday(caf);
    failedLine = -1;
    if (lines == nullptr || n < 1 || n > MAX_MENU_ITEMS) return Result::BadQuantity;

    // 1. Check every line, counting what earlier lines of this tray already claim.
    int portions[MAX_MENU_ITEMS] = {0};  // per item: portions claimed by earlier lines
    int entries[MAX_MENU_ITEMS] = {0};   // per item: cooking-queue entries claimed
    for (int i = 0; i < n; i++) {
        int item = lines[i].itemIndex;
        bool inRange = item >= 0 && item < MAX_MENU_ITEMS;
        Result r = checkReserve(caf, user, item, lines[i].quantity, inRange ? portions[item] : 0,
                                inRange ? portions[item] : 0, inRange ? entries[item] : 0, teacher);
        if (r != Result::Ok) {
            failedLine = i;
            return r;  // nothing has been changed
        }
        portions[item] += lines[i].quantity;
        entries[item]++;
    }

    // 2. The coupon, if any: checked on the whole tray before anything is booked.
    int subtotal = 0;
    for (int i = 0; i < n; i++) subtotal += caf.menu.items[lines[i].itemIndex].priceTaka * lines[i].quantity;
    int discount = 0;
    const std::string code = couponCodeNormal(ctx.coupon);
    if (!code.empty()) {
        Result cr = checkCoupon(caf, code, ctx.role, user, subtotal, discount);
        if (cr != Result::Ok) return cr;
    }

    // 3. Book them all. Every check above already passed under the same lock, so
    // nothing is checked again: the clock may tick past the cutoff by now, and a
    // second check could then refuse a later line after earlier ones were booked.
    const int token = caf.nextToken++;  // the whole tray is one order: one token
    std::string codes, body = "Your token is " + tokenText(token) + ". Show it at the counter when you collect.\n\n" +
                              "Your reservations are confirmed:\n";
    int total = 0, given = 0;
    for (int i = 0; i < n; i++) {
        Reservation* r = bookChecked(caf, user, lines[i].itemIndex, lines[i].quantity, token);
        const MenuItem& m = caf.menu.items[lines[i].itemIndex];
        int lineTotal = m.priceTaka * lines[i].quantity;
        total += lineTotal;
        if (discount > 0) {
            // the discount is split in proportion to each dish's price; the last dish takes the rounding
            int share = (i == n - 1) ? discount - given : (subtotal > 0 ? discount * lineTotal / subtotal : 0);
            if (share > lineTotal) share = lineTotal;
            r->coupon = code;
            r->discountTaka = share;
            given += share;
        }
        if (createdIds) createdIds[i] = r->id;
        codes += (i ? ", " : "") + resCode(r->id);
        body += resCode(r->id) + "  " + m.name + " x " + std::to_string(lines[i].quantity) + "  " + taka(lineTotal) +
                "\n";
    }
    if (discount > 0) {
        Coupon& cp = caf.coupons[findCoupon(caf, code)];
        cp.uses++;
        body += "Coupon " + code + " (" + cp.occasion + ", " + couponText(cp) + "): -" + taka(given) + "\n";
        total -= given;
    }
    body += "Total to pay at the counter: " + taka(total) + "\n" +
            "We will email you when each dish is ready for collection.\n" + "You can cancel until " +
            formatMinuteOfDay(caf.settings.cancelDeadlineMinute) + " today.";
    nlAppend(out, NotifType::Confirmation, user, "Reservations confirmed: " + codes, body,
             createdIds ? createdIds[0] : 0);
    return Result::Ok;
}

Result reserveWithNote(Cafeteria& caf, const std::string& user, int itemIndex, int quantity,
                       NotificationList& out, Reservation** created, const std::string& note, bool teacher) {
    cafEnsureToday(caf);
    Reservation* booked = nullptr;
    Result res = reserveCore(caf, user, itemIndex, quantity, &booked, teacher);
    if (created) *created = booked;
    if (res != Result::Ok) return res;
    MenuItem* item = menuAt(caf.menu, itemIndex);
    Reservation* r = booked;
    std::string code = resCode(r->id);
    nlAppend(out, NotifType::Confirmation, user, "Reservation " + code + " confirmed",
             note + "Your token is " + tokenText(r->token) + ". Show it at the counter when you collect.\n\n" +
                 "Reservation " + code + " confirmed: " + item->name + " x " +
                 std::to_string(quantity) + ".\n" +
                 "We will email you when it is ready for collection.\n" +
                 "You can cancel until " + formatMinuteOfDay(caf.settings.cancelDeadlineMinute) +
                 " today.",
             r->id);
    return Result::Ok;
}

Result cancelReservation(Cafeteria& caf, const std::string& user, int reservationId, NotificationList& out) {
    cafEnsureToday(caf);
    Reservation* r = rlFindById(caf.reservations, reservationId);
    if (r == nullptr) return Result::NotFound;
    if (r->user != user) return Result::NotOwner;
    if (r->status != ResStatus::Reserved) return Result::NotCancellable;
    if (r->day != dayKeyOf(caf.clock->now()) ||
        !beforeMinuteOfDay(caf, caf.settings.cancelDeadlineMinute))
        return Result::DeadlinePassed;

    r->status = ResStatus::Cancelled;  // stays in the cooking queue; skipped at the front
    MenuItem* item = menuAt(caf.menu, r->itemIndex);
    if (item) item->reservedToday -= r->quantity;
    // A coupon's use comes back when every dish of its order is cancelled.
    if (!r->coupon.empty()) {
        bool orderLeft = false;
        for (const Reservation* o = caf.reservations.head; o != nullptr && !orderLeft; o = o->next)
            orderLeft = o != r && o->day == r->day && o->token == r->token && o->status != ResStatus::Cancelled;
        int ci = findCoupon(caf, r->coupon);
        if (!orderLeft && ci >= 0 && caf.coupons[ci].uses > 0) caf.coupons[ci].uses--;
    }
    leaveWaitlist(caf, user, r->itemIndex);   // cancelling means fewer portions, never a re-booking
    promoteWaitlist(caf, r->itemIndex, out);  // the freed portion goes to the first person waiting
    return Result::Ok;
}

int listUserReservations(const Cafeteria& caf, const std::string& user,
                         Reservation** outArr, int cap) {
    int n = 0;
    for (Reservation* r = caf.reservations.head; r != nullptr && n < cap; r = r->next) {
        if (r->user == user) outArr[n++] = r;
    }
    return n;
}

std::string durationText(int minutes) {
    if (minutes < 0) minutes = 0;
    int h = minutes / 60, m = minutes % 60;
    std::string text;
    if (h > 0) text = std::to_string(h) + (h == 1 ? " hour" : " hours");
    if (m > 0 || h == 0) {
        if (!text.empty()) text += " ";
        text += std::to_string(m) + (m == 1 ? " minute" : " minutes");
    }
    return text;
}

static const std::string& itemName(const Cafeteria& caf, const Reservation* r) {
    static const std::string unknown = "food";
    const MenuItem* item = menuAt(caf.menu, r->itemIndex);
    return item ? item->name : unknown;
}

Result markReady(Cafeteria& caf, const std::string& staff, int itemIndex, int portions,
                 NotificationList& out, ReadyReport& report) {
    (void)staff;
    cafEnsureToday(caf);
    report.madeReady = 0;
    report.skipped = 0;
    report.leftWaiting = 0;
    MenuItem* item = menuAt(caf.menu, itemIndex);
    if (item == nullptr) return Result::BadItem;
    if (item->kind != ItemKind::Fresh) return Result::NotFresh;
    if (portions < 0) return Result::InvalidValue;

    ResQueue& q = caf.cooking[itemIndex];
    time_t now = caf.clock->now();
    int portionsLeft = portions;
    while (!qIsEmpty(q)) {
        Reservation* r = qPeek(q);
        if (r->status != ResStatus::Reserved) {  // cancelled: skip it
            qDequeue(q);
            report.skipped++;
            continue;
        }
        if (portions > 0 && r->quantity > portionsLeft) break;
        qDequeue(q);
        portionsLeft -= r->quantity;
        r->status = ResStatus::Ready;
        r->readyAt = now;
        r->lastNoticeAt = now;
        // D7: later setting changes apply only to food marked ready after them.
        r->expiresAt = now + (time_t)caf.settings.freshnessMinutes * 60;
        r->reminderMinutes = caf.settings.reminderIntervalMinutes;
        qEnqueue(caf.reminders, r);  // capacity covers every reservation (see cafInit)
        report.madeReady++;

        std::string code = resCode(r->id);
        nlAppend(out, NotifType::Ready, r->user, "Your " + item->name + " (" + code + ") is ready",
                 (r->token > 0 ? "Token " + tokenText(r->token) + ".\n" : std::string()) +
                     "Your " + item->name + " (" + code + ") is ready for collection.\n" +
                     "It stays fresh for about " + durationText(caf.settings.freshnessMinutes) +
                     " (until " + formatClock(now + (time_t)caf.settings.freshnessMinutes * 60) + ").",
                 r->id);
    }
    report.leftWaiting = q.count;
    // The cooking queue has room now: a portion freed earlier may have been
    // stuck behind a full queue (cancelled entries stay until dequeued).
    promoteWaitlist(caf, itemIndex, out);
    return Result::Ok;
}

Result markCollected(Cafeteria& caf, const std::string& staff, int reservationId,
                     bool& undoRecorded) {
    undoRecorded = false;
    Reservation* r = rlFindById(caf.reservations, reservationId);
    if (r == nullptr) return Result::NotFound;
    if (r->status != ResStatus::Ready) return Result::NotReady;
    r->status = ResStatus::Collected;  // leaves the reminder queue when it reaches the front

    StaffAction a;
    a.type = ActionType::MarkCollected;
    a.staff = staff;
    a.itemIndex = r->itemIndex;
    a.reservationId = r->id;
    a.oldValue = (int)ResStatus::Ready;
    a.newValue = (int)ResStatus::Collected;
    a.at = caf.clock->now();
    a.description = "Marked " + resCode(r->id) + " (" + itemName(caf, r) + ") collected";
    undoRecorded = stPush(caf.history, a);
    return Result::Ok;
}

// D9: a new day. Uncooked reservations expire, counters reset, cooking queues
// empty, and finished reservations from earlier days move to the archive list.
static void rollover(Cafeteria& caf, int newDay) {
    for (Reservation* r = caf.reservations.head; r != nullptr; r = r->next) {
        if (r->day < newDay && r->status == ResStatus::Reserved) r->status = ResStatus::Expired;
    }
    for (int i = 0; i < caf.menu.count; i++) {
        if (caf.menu.items[i].kind == ItemKind::Fresh) caf.menu.items[i].reservedToday = 0;
        qClear(caf.cooking[i]);
        wqClear(caf.waitlists[i]);  // yesterday's waitlist ends with the day
    }
    // Drop non-Ready entries from the reminder queue (keeping order) so no
    // queue points at a node we are about to move.
    int n = caf.reminders.count;
    for (int i = 0; i < n; i++) {
        Reservation* r = qDequeue(caf.reminders);
        if (r->status == ResStatus::Ready) qEnqueue(caf.reminders, r);
    }
    // One pass, keeping the previous node, so each move is O(1): O(n) in all.
    Reservation* prev = nullptr;
    Reservation* r = caf.reservations.head;
    while (r != nullptr) {
        Reservation* next = r->next;
        if (r->day < newDay && r->status != ResStatus::Ready) {
            rlAppendNode(caf.archive, rlUnlinkAfter(caf.reservations, prev));
        } else {
            prev = r;
        }
        r = next;
    }
    caf.currentDay = newDay;
    caf.nextToken = 1;  // tokens start again each day
}

int ordersAhead(const Cafeteria& caf, const Reservation* r) {
    if (r == nullptr || r->status != ResStatus::Reserved || r->itemIndex < 0 || r->itemIndex >= MAX_MENU_ITEMS)
        return -1;
    const ResQueue& q = caf.cooking[r->itemIndex];
    int ahead = 0;
    for (int i = 0; i < q.count; i++) {
        const Reservation* x = qAt(q, i);
        if (x == r) return ahead;
        if (x->status == ResStatus::Reserved) ahead++;
    }
    return -1;
}

void cafEnsureToday(Cafeteria& caf) {
    int today = dayKeyOf(caf.clock->now());
    if (today != caf.currentDay) rollover(caf, today);
}

void timerTick(Cafeteria& caf, NotificationList& out) {
    time_t now = caf.clock->now();
    cafEnsureToday(caf);
    closeWaitlistsAtCutoff(caf, out);

    // Every reminder is due one interval after the previous notice, so the
    // front of the queue is always the next one due (proposal section 8).
    while (!qIsEmpty(caf.reminders)) {
        Reservation* r = qPeek(caf.reminders);
        if (r->status != ResStatus::Ready) {  // collected: leaves the queue
            qDequeue(caf.reminders);
            continue;
        }
        std::string code = resCode(r->id);
        const std::string& name = itemName(caf, r);
        const time_t interval = (time_t)r->reminderMinutes * 60;
        time_t expiresAt = r->expiresAt;
        if (now >= expiresAt) {
            qDequeue(caf.reminders);
            r->status = ResStatus::Expired;
            nlAppend(out, NotifType::Expired, r->user, "Your " + name + " (" + code + ") has expired",
                     "Your " + name + " (" + code + ") was not collected within its freshness window " +
                         "and has expired. Please reserve again next time.",
                     r->id);
            continue;
        }
        time_t due = r->lastNoticeAt + interval;
        if (now < due) break;  // the front is not due, so nothing behind it is
        qDequeue(caf.reminders);
        // Keep the schedule anchored to the ready time unless we fell a whole
        // interval behind (e.g. the server was down).
        r->lastNoticeAt = (now - due < interval) ? due : now;
        int minutesLeft = (int)((expiresAt - now) / 60);
        std::string left = minutesLeft >= 60
                               ? std::to_string(minutesLeft / 60) + (minutesLeft / 60 == 1 ? " hour" : " hours")
                               : durationText(minutesLeft);
        nlAppend(out, NotifType::Reminder, r->user, "Reminder: your " + name + " (" + code + ") is ready",
                 "Reminder: your " + name + " (" + code + ") is ready. About " + left +
                     " of freshness left.",
                 r->id);
        qEnqueue(caf.reminders, r);
    }
}
