# Development notes

Why the system is built the way it is, the trade-offs it accepts, and ideas that were
considered but not built. For the overall design see
`docs/architecture/ADR-001-server-architecture.md`; for test results see
`docs/testing/test-report.md`.

## Design decisions

### Data and storage
- **Text files, written atomically.** Every file in `data/` is rewritten through a temporary file and a
  rename, so a crash leaves either the old or the new version, never half of one.
- **Portions reserved today are not stored.** They are recounted from today's reservations when the
  server starts, so the counter and the list can never disagree.
- **`settings.txt` keeps the current day and the next reservation ID.** A server restarted the next
  morning still runs the day rollover, and IDs are never reused after old reservations are archived.
- **Finished reservations are moved, not deleted.** The day rollover unlinks earlier days' nodes into an
  archive list, which storage appends to `history.txt`. The move is one O(n) pass that keeps the
  previous node, so each unlink is O(1).
- **A lock file stops a second server on the same data folder.** It holds the server's process ID; a
  lock left by a process that no longer exists is treated as stale. The admin tool refuses to change
  accounts while a live server holds the lock.

### Rules
- **Someone else's reservation looks like one that does not exist.** "Not yours" and "not found" give
  the same message, so IDs cannot be probed.
- **Marking food ready reports what happened** (`madeReady`, `skipped` cancelled entries, `leftWaiting`)
  instead of a single number.
- **Reminders keep their original rhythm.** The next reminder is due at ready time + k × interval, not
  "an interval after the last one", so a timer that runs late does not drift.
- **Undoing "collected" does not queue a second reminder** for a reservation already in the reminder
  queue.
- **Waitlist promotions email from inside the rules code**, so no caller can forget to send them. A
  person who cancels their own portion is never handed it back from the waitlist.

### Accounts and security
- **Verification codes and passwords are Argon2id hashes** (libsodium). A code stops working after 5
  wrong tries or 15 minutes. Verifying asks for the password again, so a stranger who re-registers
  someone's email during the pending window cannot get their own password verified by the owner's code.
- **Logging in on the wrong portal** (staff on the public page or the reverse) gives "wrong login or
  password" without checking the password, so it does not reveal the account type.
- **Login throttling instead of a lock.** Failed logins are counted per address and per account +
  address; past a free allowance each failure doubles the wait (2, 4, 8 s … up to `lockout_minutes`).
  An earlier version locked the account for 15 minutes after 5 failures, which let anyone who knew a
  login lock its owner out. An account-wide count (for guesses from many addresses) waits at most a
  minute at a time, and does not apply on the last 4 addresses the account signed in from (kept in
  memory), so steady guessing cannot hold the owner up at a computer they have used before. Exempting
  every address with no failures of its own was rejected: each fresh address would get a guess past
  the account-wide count. Attempts are counted before the password check, so guesses sent at the same time cannot all
  slip through; a right password takes its count back.
- **Password hashing runs outside the server lock**, two at a time with a short queue, so one login never
  holds up other requests; each address is also limited to a burst of password checks before it may
  queue.
- **POST requests need the `X-Cafe: 1` header** (a cross-site form cannot set it) in addition to
  `SameSite=Strict` cookies.
- **Sessions live in memory.** A restart signs everyone out.
- **The SMTP password is never written to disk.** It comes from the `CAFE_SMTP_PASSWORD` environment
  variable and reaches curl through a pipe on its standard input.

### Web pages
- JSON output escapes `<` and `>`, and the pages build the DOM with `textContent`, never `innerHTML`.
- The pages have no inline scripts or styles, so the Content-Security-Policy can stay strict.

## Known limits and accepted trade-offs
- One mutex serialises requests: plenty for one cafeteria.
- Emails are sent by the request or timer thread after the lock is released; a slow SMTP server slows
  that one request.
- Only implicit TLS (`smtps://`, port 465) is supported, not STARTTLS on port 587.
- `history.txt` is appended before `reservations.txt` is rewritten; a crash between the two can
  duplicate history rows.
- `reservations.txt` and `waitlist.txt` are separate atomic writes; a crash between them can leave a
  promoted person also on the waitlist.
- Email retries are at-least-once: a crash right after a delivery can send it again.
- Throttle counts are kept in memory and start again after a restart.
- Real SMTP delivery has not been tested against a live account.

## Ideas not built
- An append-only staff action log (who did what, kept across restarts), next to the in-memory undo stack.
- An end-of-day summary per item: reserved, collected, expired and cancelled portions.
- A Bangla / English switch for the public pages.
- More admin-tool commands: list staff, reset a password, remove a staff account.
- Resending a verification code from the page, and password reset by emailed code.
- A printable kitchen sheet of each cooking queue in FIFO order.
- A hand-built hash table for user lookup (O(1) instead of O(m)); it would add a fifth structure beyond
  the course's four.
