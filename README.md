# htttps server

A small HTTPS static file server in C17, with a static site that explains how it works.

No framework, no package manager in the server, no generated code. One `server.c`, one
OpenSSL context, four threads, a fixed-size queue, and a makefile. The frontend is plain
HTML and JavaScript with a Tailwind stylesheet compiled ahead of time, so the page does not
need a CDN or a network connection to look right.

It serves files out of `./public` on `https://localhost:8080`. That is the whole product.

## Stress test and overview

![Screen recording: the README and source, the served pages, then an ApacheBench run beside btop](vid/stress-test.gif)

The clip runs about two minutes. It opens on the README and `server.c`, walks through both
pages, then runs `ab -n 100000 -c 20 https://localhost:8080/` with the server log and `btop`
alongside. Everything is loopback on one machine, so treat the numbers on screen as a smoke
test from a single run, not a benchmark.

---

## What's in the box

- **C17** compiled with `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`
- **TLS** through OpenSSL, configured from `cert.pem` and `key.pem`
- **A fixed pool of 4 POSIX threads** pulling sockets from a **64-slot bounded queue**
- **Canonical path confinement** with `realpath()`, so traversal and escaping symlinks are refused
- **Accept-loop error handling** for `EINTR`, `ECONNABORTED`, and descriptor exhaustion
- **A real request inspector** in the browser: it calls the server with `fetch()` and shows
  the status, `Content-Type`, body size, and round-trip time it actually measured

Responses are HTTP/1.1 with `Connection: close`. One request per connection, then the socket
is closed. That keeps the code short, and it also means every asset on a page pays for its
own TLS handshake. More on that below.

---

## Quick start

You need `gcc`, `make`, and OpenSSL development headers (`libssl-dev` on Debian/Ubuntu).

**1. Make a certificate.** The server reads `./cert.pem` and `./key.pem` from the directory
you start it in, so put them at the repository root:

```sh
openssl req -x509 -newkey rsa:2048 -nodes \
  -keyout key.pem -out cert.pem -days 365 \
  -subj "/CN=localhost" \
  -addext "subjectAltName=DNS:localhost,IP:127.0.0.1"
```

Both files are in `.gitignore`. Keep it that way.

**2. Build.**

```sh
make
```

**3. Run it from the repository root.**

```sh
./server
```

It prints the port and the pool size, then logs every client IP, method, and path as
requests arrive. `Ctrl+C` stops it.

**4. Open it.**

<https://localhost:8080>

The certificate is self-signed, so your browser will complain the first time. Trust it
explicitly if you want the inspector to work, because `fetch()` refuses an untrusted
certificate just like any other request would.

If you only want to poke at it from the terminal:

```sh
curl -k https://localhost:8080/
curl -k https://localhost:8080/about
```

---

## One request, start to finish

This is the actual order of operations in `server.c`, not an idealized diagram.

1. **`accept()`** in the main thread. `EINTR` and `ECONNABORTED` retry immediately. Running
   out of file descriptors (`EMFILE`/`ENFILE`) sleeps for 10 ms and tries again instead of
   killing the process. Anything else is fatal.
2. **`enqueue()`** puts the descriptor in a 64-slot ring buffer. If the buffer is full, the
   acceptor waits on a condition variable instead of dropping the client.
3. **`dequeue()`** wakes one idle worker and signals that there is room in the queue again.
4. **`SSL_accept()`** runs the TLS handshake against the shared `SSL_CTX`.
5. **`read_http_headers()`** reads until `\r\n\r\n` or until the 4 KB buffer is full. A
   request that fills the buffer gets a `431`.
6. **The request line is parsed** and gated: a malformed line gets a `400`, and anything
   that is not `GET` gets a `405`.
7. **`resolve_request_path()`** decodes and resolves the URL (details in the next section).
8. **`serve_file()`** takes the size from `fstat()`, writes the headers, then streams the
   body through an `SSL_write()` loop that tolerates partial writes.
9. **`SSL_shutdown()`**, `SSL_free()`, `close()`.

`SIGPIPE` is ignored, so a client hanging up mid-write does not take the process with it.

---

## Path checking, the part that matters

The URL never touches the filesystem as-is. It goes through this:

1. The query string and fragment are cut off **before** percent-decoding, so `%3f` stays a
   literal `?` in a filename instead of becoming a fake query separator.
2. The path is percent-decoded exactly once. Malformed escapes, NUL bytes, control
   characters, and backslashes are a `400`.
3. A path ending in `/` (including just `/`) gets `index.html` appended. A path whose last
   segment has no dot gets `.html` appended, which is why `/about` serves
   `public/about.html`.
4. The candidate is built under `./public` and canonicalized with `realpath()`. The docroot
   is canonicalized once, on first use.
5. The resolved path must start with the canonical docroot and must either end there or be
   followed by `/`. That boundary check is what stops `/srv/public-evil` from counting as
   inside `/srv/public`.
6. Only regular files pass. Directories and special files are a `404`.

What that buys you: `..` escapes, symlinks pointing outside `public/`, malformed encodings,
and directory requests are all turned away before a file is opened. What it does not buy
you: rate limiting, authentication, or protection from a client that opens a connection and
then says nothing. That last one is a real gap, and it is listed below.

---

## Concurrency, plainly

Four detached threads sit in a loop calling `dequeue()`. They are not created per request,
and there is no new thread per connection. One mutex guards the ring buffer; two condition
variables coordinate the two sides: `queue_not_empty` for workers, `queue_not_full` for the
acceptor.

Because the producer waits when the queue is full, load turns into latency rather than
dropped connections. That is backpressure, and it is the reason the queue is bounded at all.
A blocked worker is also why one slow client can tie up one of the four threads indefinitely
— there are no socket timeouts.

---

## The frontend

`public/` holds a two-page static site. It is served by the same C process, with the same
TLS context, out of the same docroot.

- **`/`** — what the server is, the six design decisions, the request pipeline animation,
  and the inspector.
- **`/about`** — a step-by-step request walkthrough, the security model, the honest list of
  limitations, and build instructions.

The pipeline is a local animation, not telemetry. It has no idea what the server is doing;
it plays the stages while a request is in flight. The inspector is the opposite: every
number in it comes from a real request your browser made.

A few details worth knowing:

- The inspector only accepts same-origin input. A full URL to another host is refused
  before any network call, so the tool cannot be used as a request forwarder.
- Round-trip time is `performance.now()` around the `fetch()`, so it includes DNS (usually
  cached), TCP, TLS, the server's work, and the response headers. It is a client-side
  measurement of one request, not a benchmark.
- Cross-origin, a bad certificate, or a server that is not running shows up as a network
  error, not a fake status code. The page says so instead of guessing.
- The animation toggle writes to `localStorage`, and `prefers-reduced-motion` is honored on
  first visit.

The stylesheet is generated, not loaded from a CDN:

```sh
npm install
npm run build:css     # → public/output.css
npm run watch:css     # rebuild on change while editing
```

Tailwind scans `public/*.html` and `public/app.js` through `@source` in
`tailwind/input.css`. `public/output.css` is a plain static file in `public/`, so you do not
need Node just to look at the site — only when you change markup or styles.

---

## Layout

```
server.c              the server: sockets, TLS, queue, path checks, responses
makefile              one rule, strict warnings, -O2
cert.pem / key.pem    local TLS credentials (ignored by git)

public/
  index.html          overview, architecture cards, pipeline, inspector
  about.html          request lifecycle, security notes, limitations
  app.js              inspector, request log, replay, motion toggle
  output.css          compiled Tailwind output
  favicon.svg         inline SVG icon

tailwind/input.css    design tokens, component classes, keyframes
package.json          build:css / watch:css scripts

vid/stress-test.gif   screen recording used in this README (8 MB, 5 fps)
```

---

## What it deliberately does not do

Better to say these out loud than to let you find them at 2 a.m.

- **No keep-alive and no HTTP/2.** One request per connection, `Connection: close`. A page
  with several assets pays for several handshakes.
- **No timeouts.** Blocking sockets, four workers. A client that connects and stalls holds a
  worker until the OS gives up. `SO_RCVTIMEO`/`SO_SNDTIMEO` would fix the easy half of this.
- **GET only.** `HEAD`, `POST`, and everything else get a `405`. There are no range requests,
  no conditional requests, and no caching headers.
- **No compression**, no directory listing, no index fallback beyond `index.html` in the
  requested directory.
- **No authentication, sessions, rate limiting, or access logs on disk.** Request logs go to
  stdout as plain `printf` lines.
- **Self-signed certificate.** Trust is manual and local. This is not a public deployment
  recipe.
- **No benchmark claims.** The README quotes no throughput or latency figures. Numbers in
  the screen recording come from one local `ab` run on loopback, not a performance result.

---

## Checking it by hand

Start the server, then:

```sh
# normal files
curl -sk -o /dev/null -w '%{http_code}\n' https://localhost:8080/
curl -sk -o /dev/null -w '%{http_code}\n' https://localhost:8080/output.css

# extensionless path maps to about.html
curl -sk -o /dev/null -w '%{http_code}\n' https://localhost:8080/about

# encoded traversal — realpath plus the prefix check should give 403
curl -sk --path-as-is -o /dev/null -w '%{http_code}\n' \
  'https://localhost:8080/%2e%2e%2fkey.pem'

# missing file
curl -sk -o /dev/null -w '%{http_code}\n' https://localhost:8080/missing-page

# method gate
curl -sk -X POST -o /dev/null -w '%{http_code}\n' https://localhost:8080/
```

Expected: `200`, `200`, `200`, `403`, `404`, `405`.

To see the `431`, send a header block larger than 4 KB. To see the `400`, try a malformed
escape like `/%zz`.

---

## If you keep going

The three changes that would matter most, in order:

1. **Socket timeouts.** Bounds a stalled client to a finite amount of worker time.
2. **Keep-alive.** Reuses the handshake across assets. This is the biggest win for a page
   with a stylesheet, a script, and a favicon.
3. **An event loop.** `epoll` would let one thread juggle many connections, at the cost of
   the straightforward blocking code that makes this readable.

After that: `HEAD` support, `Last-Modified`/`ETag`, a small MIME table expansion, and an
access log that is not just `printf`.

---

No license file yet. If you plan to share this, add one — MIT or BSD-2-Clause fit the
project's size and spirit.
