// "N orders ahead of you": a reservation's place in its dish's cooking queue.
#include "testing.h"
#include "cafe_fixture.h"

TEST(orders_ahead_counts_waiting_reservations_in_front) {
    CafeFixture f;
    Reservation* a = f.reserveOk(ALICE, KHICHURI, 1);
    Reservation* b = f.reserveOk(BOB, KHICHURI, 2);
    Reservation* c = f.reserveOk(CAROL, KHICHURI, 1);
    Reservation* other = f.reserveOk(ALICE, TEHARI, 1);
    CHECK_EQ(ordersAhead(f.caf, a), 0);
    CHECK_EQ(ordersAhead(f.caf, b), 1);
    CHECK_EQ(ordersAhead(f.caf, c), 2);
    CHECK_EQ(ordersAhead(f.caf, other), 0);  // each dish has its own queue
}

TEST(orders_ahead_skips_cancelled_and_ignores_finished) {
    CafeFixture f;
    Reservation* a = f.reserveOk(ALICE, KHICHURI, 1);
    Reservation* b = f.reserveOk(BOB, KHICHURI, 1);
    Reservation* c = f.reserveOk(CAROL, KHICHURI, 1);
    CHECK_EQ(cancelReservation(f.caf, BOB, b->id, f.out), Result::Ok);
    CHECK_EQ(ordersAhead(f.caf, c), 1);   // Bob's cancelled entry does not count
    CHECK_EQ(ordersAhead(f.caf, b), -1);  // not waiting any more
    Reservation* lays = f.reserveOk(ALICE, LAYS, 1);
    CHECK_EQ(ordersAhead(f.caf, lays), -1);  // packaged: no cooking queue
    (void)a;
}
