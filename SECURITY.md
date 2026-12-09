# Security policy

This is a student project for a university course. It is maintained on a best-effort basis; there is no
bug bounty.

## Reporting a vulnerability

Please report security problems privately through GitHub: on this repository, open the **Security**
tab and choose **Report a vulnerability**. Do not open a public issue with the details. If private
reporting is not available, open an issue that only asks for a private contact, without describing the
problem.

Useful in a report: what an attacker can do, the steps to reproduce it (against a local copy or the
WebAssembly demo, never a live cafeteria), and the commit you tested.

## What is protected

- **Accounts** — passwords and email verification codes are stored only as Argon2id hashes (libsodium).
  Registration is limited to university emails that match the official list.
- **Logins** — failed attempts slow down the address they come from (growing waits up to 15 minutes)
  instead of locking the account. Guesses at one account from many addresses make that account wait
  up to a minute at a time; the owner is not held by this on the last 4 addresses they signed in from,
  but on a new address a steady guesser can keep them waiting. Each address also has a flood limit
  before it can use the password-hashing queue.
- **Sessions** — random 256-bit tokens in `HttpOnly`, `SameSite=Strict` cookies (`Secure` behind
  HTTPS); roles are checked on the server for every request.
- **Requests** — POSTs need a custom header that cross-site forms cannot send; request bodies are size
  limited; JSON output is escaped and the pages never insert HTML from data.
- **Headers** — a strict Content-Security-Policy, `X-Frame-Options: DENY`, `X-Content-Type-Options:
  nosniff`, `Referrer-Policy: no-referrer`, and HSTS behind HTTPS.
- **Staff terminal** — reachable only from the computers listed in `config/staff_computers.txt`; the
  server will not start behind an HTTPS proxy while that list is empty.
- **Secrets** — the SMTP password is read from an environment variable and passed to curl through a
  pipe, never written to a file. Logs redact email addresses.
- **Files** — data files are written atomically; uploaded pictures get server-chosen names.

## Out of scope

- The WebAssembly demo on GitHub Pages runs entirely in your own browser with sample data; there is no
  server behind it to attack.
- Problems that need an attacker who already controls the server computer, its configuration files or
  the reverse proxy.
