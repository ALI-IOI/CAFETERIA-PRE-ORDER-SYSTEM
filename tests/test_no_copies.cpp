// Structures that own nodes or a new[] array cannot be copied: a copy would share
// the memory and free it twice. Checked when the tests compile.
#include "testing.h"
#include "auth/auth.h"
#include "core/cafeteria.h"
#include "email/mailer.h"
#include <type_traits>

template <typename T>
constexpr bool notCopyable() {
    return !std::is_copy_constructible<T>::value && !std::is_copy_assignable<T>::value;
}

static_assert(notCopyable<ResQueue>(), "ResQueue owns its slot array");
static_assert(notCopyable<WaitQueue>(), "WaitQueue owns its slot array");
static_assert(notCopyable<ReservationList>(), "ReservationList owns its nodes");
static_assert(notCopyable<NotificationList>(), "NotificationList owns its nodes");
static_assert(notCopyable<RetryQueue>(), "RetryQueue owns its nodes");
static_assert(notCopyable<UserList>(), "UserList owns its nodes");
static_assert(notCopyable<UniList>(), "UniList owns its nodes");
static_assert(notCopyable<SessionList>(), "SessionList owns its nodes");
static_assert(notCopyable<ThrottleTable>(), "ThrottleTable owns its array");
static_assert(notCopyable<BucketTable>(), "BucketTable owns its array");
static_assert(notCopyable<Cafeteria>(), "Cafeteria holds the lists and queues");
static_assert(notCopyable<AuthState>(), "AuthState holds the lists");

TEST(owning_structures_cannot_be_copied) {
    CHECK(notCopyable<ResQueue>());  // the real checks are the static_asserts above
}
