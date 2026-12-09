# University Cafeteria Food Pre-Order System

Students, teachers and university staff reserve freshly cooked food before a daily cutoff; the
cafeteria cooks to the reservations, marks food ready and hands it over by order token, and
everyone gets emails. A C++17 web server with a vanilla-JavaScript front end, written for the
Data Structures and Algorithms I course at BAUSTK: **all reservation logic runs on hand-built data
structures**, with no STL containers in the core (checked by a build test).

## Live demo

The real C++ server runs in your browser, compiled to WebAssembly: each browser gets its own demo
cafeteria, with a clock that starts at 08:30, an inbox for the emails and a reset button.

| Terminal | Who logs in there | Live page | Demo login |
|---|---|---|---|
| **Public login** | Students, teachers and university staff | [ali-ioi.github.io/CAFETERIA-PRE-ORDER-SYSTEM/login.html](https://ali-ioi.github.io/CAFETERIA-PRE-ORDER-SYSTEM/login.html) | `ali@uni.example` / `demo-student-pass` (more on the page) |
| **Staff login** | Cafeteria staff only | [ali-ioi.github.io/CAFETERIA-PRE-ORDER-SYSTEM/staff/login.html](https://ali-ioi.github.io/CAFETERIA-PRE-ORDER-SYSTEM/staff/login.html) | `demo.staff` / `demo-staff-pass` |

Open both in two tabs to reserve as a student and mark food ready as staff. How the browser build
works: `web-demo/README.md`. All sample people use the reserved test domain `uni.example`.

## Features

- **Reserve before the cutoff** — a menu with category tabs, search and a tray that reserves several
  dishes at once (all or nothing). Daily limits per dish and per person; cancel before the deadline.
- **Cooking queue, first come first served** — staff mark a dish ready and the "ready" emails go out in
  reservation order, skipping cancelled ones. Each person sees **how many orders are ahead of them**.
- **Reminders and freshness** — reminder emails until the food is collected, and an expiry email when its
  freshness window ends.
- **Order tokens and a token board** — every order gets a token for the day (001, 002, …); the public
  board (`/board.html`) shows which tokens are ready, numbers only. Staff hand over a whole token at once.
- **Waitlist** — join the waitlist of a sold-out dish; a cancellation or a raised limit gives the portion
  to the first person waiting, with an email.
- **Coupons** — staff make a code for an occasion (percentage or fixed amount, for everyone or one group,
  optional dates and use limit); people apply it in the tray and pay the rest at the counter.
  Removing a coupon asks for confirmation.
- **Teachers' specials** — dishes only teachers see and can order.
- **Undo** — staff can undo their latest actions (stock, limits, hand-overs, menu changes).
- **Email retry** — a failed email is retried after 1, 5 and 15 minutes and survives restarts.
- **Order history and My account** — past days, newest first; change your password.
- **University staff without a university email** — the admin tool creates their accounts.
- **Hidden staff terminal** — not linked from any public page, and only reachable from the cafeteria's
  own computers once they are listed.
- **Accessible pages** — WCAG 2.2 contrast checked by a test, every field labelled, keyboard and
  screen-reader friendly, reduced motion respected.

## Security

- **Passwords and verification codes** are Argon2id hashes (libsodium). Registration needs a university
  email that matches the official list, confirmed by an emailed 6-digit code (5 tries, 15 minutes).
- **Login throttling, not account locks.** Failures are counted per address and per account + address,
  and each further failure doubles the wait (2, 4, 8 s … at most 15 minutes), so guessing is slow and
  nobody else's guesses slow down your own address. Guesses from many addresses at one account make it
  wait up to a minute at a time; that wait does not apply on the last 4 addresses the account signed in
  from, but on a new address someone guessing steadily can keep you waiting.
- **Flood limit** — each address gets a burst of 30 password checks, then 2 a second, before it may queue
  for the (deliberately slow) password hashing.
- **Sessions** are random 256-bit tokens in `HttpOnly`, `SameSite=Strict` cookies (`Secure` behind
  HTTPS), at most 10 per person; changing the password signs out every other session.
- **CSRF and XSS** — every POST needs a custom header a cross-site form cannot send; JSON escapes `<` and
  `>`; the pages never use `innerHTML`; a strict Content-Security-Policy, `X-Frame-Options: DENY`, no
  inline scripts or styles.
- **Staff terminal** — answers "not found" to every computer not on `config/staff_computers.txt`; the
  server refuses to start with `--behind-https` while that list is empty.
- **Secrets** — the SMTP password comes from an environment variable and reaches curl through a pipe,
  never a file; logs show email addresses redacted (`a***@uni.example`).

Reporting a problem: see [SECURITY.md](SECURITY.md).

## Build and test

Needs a C++17 compiler, CMake 3.16+ and Ninja (or Make). cpp-httplib is included in `third_party/`.

- **Windows** (tested: MinGW-w64 g++ 13.1): the static libsodium in `third_party/` is used.
- **Linux / macOS** (tested: Ubuntu, g++ 15): install libsodium and pkg-config
  (`sudo apt install libsodium-dev pkg-config`).

```bash
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

CTest runs 9 suites: the unit tests, an end-to-end test that drives the real server over HTTP
(including a crash and restart), the no-STL guard, the console demo and admin tool scripts, a thread
stress test, and three page checks (WCAG contrast, hex-only colours, static page rules). GitHub Actions
runs them on Windows (MinGW), Linux, and Linux with AddressSanitizer and UndefinedBehaviorSanitizer.

| Program | Purpose |
|---|---|
| `build/cafeteria_server` | The web server (default http://127.0.0.1:8080) |
| `build/cafeteria_admin` | Creates cafeteria staff accounts (`add-staff`) and accounts for university staff with no university email (`add-person`); stop the server first |
| `build/cafeteria_console` | Console demo: drive the data structures directly, see the queues and the stack, move a fake clock (`help` lists commands) |

## Try it locally

`demo/README.md` runs the server with a sample university list, a demo staff account and a fake clock
you can move forward to show reminders and expiry.

## Running for real

1. Fill every `[CONFIRM]` placeholder; the server prints the remaining ones at start-up:
   - `config/app.cfg` — university email domain, session length, login throttling (`lockout_failures`:
     failures from one address before the waits start; `lockout_minutes`: the longest wait)
   - `config/university_list.csv` — the official list of students, teachers and university staff
     (`student`, `teacher` or `employee`; format in `config/university_list.sample.csv`). Only `employee`
     rows may leave the email blank
   - `config/staff_computers.txt` — the cafeteria counter computers' IP addresses, one per line. While it
     is empty, only the server computer itself can open the staff terminal
   - `config/smtp.cfg` — the sender account; set the password in the `CAFE_SMTP_PASSWORD` environment
     variable. Emails are sent with the `curl` program (`curl.exe` ships with Windows 10 and later)
   - `seed/menu.txt`, `seed/settings.txt` — menu, daily limits, cutoff, freshness, reminder interval
     (used on first start only; staff change them in the portal later)
2. Create cafeteria staff: `build/cafeteria_admin add-staff <login> "<full name>"`. University staff
   with no university email: `build/cafeteria_admin add-person <university ID> <personal email>`.
3. Start: `build/cafeteria_server` (options: `--port`, `--host`, `--data`, `--config`, `--behind-https`).

Data lives in `data/` (text files, written atomically). Until SMTP is configured, emails are saved as
files in `data/outbox/`.

**HTTPS:** put the server behind a reverse proxy that terminates HTTPS (e.g. Caddy or nginx) on the same
computer and start it with `--behind-https`, so cookies are marked `Secure`. The server then refuses to
start until `config/staff_computers.txt` lists at least one computer: behind the proxy every request
arrives from 127.0.0.1, which the empty-list default would treat as the cafeteria's own computer. For the
same reason, restrict `/staff/` and `/api/staff/` to the counter PCs at the proxy. Login throttling uses
the address the proxy adds last to `X-Forwarded-For`.

## Data structures

| Structure | Where | Used for |
|---|---|---|
| Array | `src/ds/menu_array.*` | Menu, packaged stock, fresh portions (O(1) by index) |
| Linked list | `src/ds/reservation_list.*`, `src/auth/users.*` | Reservations (tail insert O(1), search/cancel O(n)); user accounts; university list; sessions; order history (merge sort, newest first, O(n log n)) |
| Circular queue | `src/ds/res_queue.*` | One cooking queue per fresh item (FIFO "ready" emails, cancelled entries skipped, "orders ahead of you"); the reminder queue (front = next reminder due) |
| Array stack | `src/ds/action_stack.*` | Staff action history; "undo the latest action" (LIFO) |
| Circular queue | `src/ds/wait_queue.*` | Waitlist per sold-out fresh item: a freed portion goes to the first person waiting |
| Linked queue | `src/email/mailer.*` | Emails that failed to send, retried after 1, 5 and 15 minutes |
| Fixed array | `src/core/coupons.cpp` | Coupons, up to 64, in the order staff made them; lookup by code O(c) |
| Insertion sort | `src/core/staff.cpp` (`staffOrdersSorted`) | The staff order list: newest token first, each order's dishes in reservation order |
| Direct-address array | `src/core/tokens.cpp` | Order tokens: today's reservations grouped by token in one pass, O(n + t) |
| Fixed table + token bucket | `src/auth/throttle.*` | Login failure counts per address and per account + address; per-address flood limit |

Rules live in `src/core/` (`cafeteria.cpp`, `staff.cpp`), storage in `src/storage/`, security in
`src/auth/`, email in `src/email/`, the HTTP server in `src/server/`, pages in `web/`. Design:
`docs/architecture/ADR-001-server-architecture.md`. Decisions and trade-offs: `docs/dev-notes.md`.
Test report: `docs/testing/test-report.md`.

## Pages and design

| Page | Who | What |
|---|---|---|
| `/` | everyone | Landing page: the "Now serving" token stamp, how it works, today's times |
| `/board.html` | everyone | The token board for the screen at the counter; numbers only, updates every 5 seconds |
| `/login.html`, `/register.html` | students, teachers, university staff | Log in; register with university email + ID and an emailed code |
| `/menu.html` | students, teachers, university staff | Menu, tray with coupons, waitlist for sold-out dishes |
| `/reservations.html` | students, teachers, university staff | Today's tokens and reservations (with orders ahead in the queue), order history |
| `/account.html` | students, teachers, university staff | University details; change password |
| `/staff/portal.html` | cafeteria staff, from the listed counter computers | Token counter, kitchen, orders placed, menu items, coupons, reservations, packaged stock, settings, undo |

Prices are shown only; people pay at the counter. Fresh dishes and packaged items use simple drawings
made for this site (`web/img/demo/`, `web/img/products/`); staff can upload their own picture (JPEG, PNG
or WebP up to 2 MB). Starting prices are Bangladesh retail prices read on chaldal.com and arogga.com on
2026-11-09; items whose price could not be confirmed show "Price at counter" until staff set it.

The "chili and rice" theme: a rice-cream page (`#FBF1E4`), tamarind-brown text (`#2A1410`), a chili-red
header and main buttons (`#B42318`), turmeric (`#F2B531`) only as a filled mark with dark text on it,
curry-leaf green (`#2F6B3C`) and mint (`#9ED7C3`) as second voices. Headings use Cormorant Garamond
(self-hosted). All colours are hex tokens at the top of `web/css/app.css`; the page tests keep every
page to the type and spacing scales, square corners, no shadows and no motion over 300 ms.

## Known limits

- Sessions and login-throttle counts are kept in memory; a restart signs everyone out.
- One mutex serialises requests: plenty for one cafeteria.
- Real SMTP delivery has not been tested against a live account.

## Licence

MIT (see `LICENSE`). Included third-party code keeps its own licence: cpp-httplib (MIT,
`third_party/httplib/LICENSE`), libsodium (ISC, `third_party/libsodium/LICENSE`) and the Cormorant
Garamond font (SIL Open Font License, `web/fonts/OFL.txt`).
