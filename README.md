# dlog

A high-performance C logging library with buffered I/O, log rotation, log levels, and remote logging support.

## Features

- **Buffered writes** — logs are accumulated in a 64 KB in-memory buffer and flushed every 10 ms or when the buffer reaches 32 KB, drastically reducing I/O syscalls compared to line-by-line file writes
- **Log rotation** — rotate log files by size, minute, hour, or day; old files are renamed with index suffixes automatically
- **Log expiration** — automatically delete log files older than a configurable retention period; the log directory is scanned, so files left over from a time the process was not running are removed too. The period is counted by calendar, and the file of the current period is never deleted
- **Nine log levels** — `FATAL`, `ERROR`, `WARN`, `INFO`, `NOTICE`, `DEBUG`, `TRACE`, `USER1`, `USER2`; levels can be toggled at runtime
- **Remote UDP logging** — forward log messages to a remote `dlog_server` over UDP
- **Thread-safe** — logging, checking and flushing are protected by a per-instance `pthread_mutex`; several instances can be used from several threads
- **Stack backtrace** — `dlog_backtrace()` captures and logs a full call stack using `backtrace_symbols`; `dlog_backtrace_signal()` writes the stack of a crash from a signal handler
- **Fatal callback** — register a `dlog_on_fatal` callback to be invoked on every `log_fatal` call (e.g. to send an alert)
- **Automatic flush on exit** — registers an `atexit` handler that flushes all open log instances on normal exit
- **Standalone log server** — `dlog_server` is a ready-to-use UDP daemon that receives and persists remote log messages

## Log Levels

| Macro | Flag | Description |
|-------|------|-------------|
| `log_vip` | always on | Critical messages, bypasses the level flag |
| `log_fatal` | `DLOG_FATAL` | Fatal errors; also triggers `dlog_on_fatal` callback |
| `log_error` | `DLOG_ERROR` | Non-fatal errors |
| `log_warn` | `DLOG_WARN` | Warnings |
| `log_info` | `DLOG_INFO` | Informational messages |
| `log_notice` | `DLOG_NOTICE` | Notable events |
| `log_debug` | `DLOG_DEBUG` | Debug output |
| `log_trace` | `DLOG_TRACE` | Fine-grained tracing |
| `log_user1` | `DLOG_USER1` | User-defined level 1 |
| `log_user2` | `DLOG_USER2` | User-defined level 2 |
| `log_exception` | `DLOG_FATAL` | Fatal + automatic stack backtrace |

The macros write to the instance `dlog_default` points to, filtered by the bitmask `dlog_default_flag`. While `dlog_default` is `NULL` they write to syslog instead.

Each macro prepends the source file, line number, and function name automatically:

```
[2024-01-15 12:34:56.789012] [error]main.c:42(process_request): connection refused
```

## Building

```bash
# Build the test binary and the log server
make

# Build and run the self-checking test
make test

# Use it in your own program: just add dlog.c and dlog.h
gcc -o app main.c dlog.c -rdynamic -pthread
```

## Quick Start

```c
#include "dlog.h"

int main(void)
{
    // Create a log handler: rotate daily, no size limit, keep 30 days
    dlog_t *log = dlog_init("logs/app", DLOG_SHIFT_BY_DAY, 0, 0, 30);
    if (log == NULL) {
        fprintf(stderr, "dlog_init failed\n");
        return 1;
    }

    // Set as the default log and enable desired levels
    dlog_default = log;
    dlog_default_flag = DLOG_FATAL | DLOG_ERROR | DLOG_WARN | DLOG_INFO;

    log_info("server started");
    log_error("something went wrong: %s", strerror(errno));
    log_fatal("unrecoverable error, shutting down");

    // Flush remaining buffer on exit (also done automatically via atexit)
    dlog_flush_all();
    return 0;
}
```

## API Reference

### Initialization

```c
dlog_t *dlog_init(const char *base_name, int flag, size_t max_size,
                  int log_num, int keep_time);
```

| Parameter | Description |
|-----------|-------------|
| `base_name` | Path prefix for log files, e.g. `"logs/app"` |
| `flag` | Shift type combined with optional flags (see below) |
| `max_size` | Maximum file size in bytes before rotation (0 = unlimited) |
| `log_num` | Maximum number of size-rotated files to keep (0 = unlimited) |
| `keep_time` | Number of time units (days/hours/minutes) to retain old files (0 = keep forever; ignored by `DLOG_SHIFT_BY_SIZE`) |

**Shift types** (mutually exclusive, required):

| Constant | Description |
|----------|-------------|
| `DLOG_SHIFT_BY_SIZE` | Rotate when file reaches `max_size` |
| `DLOG_SHIFT_BY_MIN` | Rotate every minute |
| `DLOG_SHIFT_BY_HOUR` | Rotate every hour |
| `DLOG_SHIFT_BY_DAY` | Rotate every day |

**Optional flags** (OR-combined with shift type):

| Flag | Description |
|------|-------------|
| `DLOG_NO_CACHE` | Write to disk immediately on every log call |
| `DLOG_REMOTE_LOG` | Send logs to a remote UDP server (pass `struct sockaddr_in *` as `base_name`) |
| `DLOG_NO_TIMESTAMP` | Omit the timestamp prefix from each line |

```c
// Examples
dlog_init("app", DLOG_SHIFT_BY_DAY, 0, 0, 30);
dlog_init("app", DLOG_SHIFT_BY_SIZE, 500*1024*1024, 10, 0);
dlog_init("app", DLOG_SHIFT_BY_HOUR | DLOG_NO_CACHE, 0, 24, 7);
```

### Logging

```c
// Write a formatted message (thread-safe). errno is not changed, and %m
// prints the errno of the caller
int dlog(dlog_t *log, const char *fmt, ...);
int dlogv(dlog_t *log, const char *fmt, va_list ap);

// Write to stderr (unbuffered, no log object needed)
void dlog_stderr(const char *fmt, ...);

// Write to syslog
void dlog_syslog(const char *fmt, ...);

// Log a stack backtrace
void dlog_backtrace(dlog_t *log);

// Write a stack backtrace to the log file from a signal handler
void dlog_backtrace_signal(dlog_t *log);
```

### Level flags

```c
// Parse a comma/space-separated level string into a bitmask
// Accepts: "fatal", "error", "warn", "info", "notice", "debug", "trace", "user1", "user2"
int dlog_read_flag(const char *str);

// Example
dlog_default_flag = dlog_read_flag("fatal, error, warn, info");

// Dynamically raise or lower the active log level by one step
void dlog_level_up(void);
void dlog_level_down(void);
```

`dlog_level_up` and `dlog_level_down` can be called while other threads are logging, for example from a signal handler of `SIGUSR1` / `SIGUSR2`: the macros read the flag with an atomic load.

### Flushing and checking

```c
// Flush a single log to disk now
void dlog_flush(dlog_t *log);

// Flush all open logs to disk
void dlog_flush_all(void);

// Flush all open logs from a signal handler: async-signal-safe functions
// only, never blocks on a lock, no rotation
void dlog_flush_all_signal(void);

// Check whether a log needs flushing (call from main loop or timer)
void dlog_check(dlog_t *log, struct timeval *tv);
void dlog_check_all(void);
```

dlog has no background thread: a buffer is only checked when the next line is logged. If the program goes idle after a burst of logs, the last lines stay in the buffer, so call `dlog_check_all()` from your event loop or a timer. A program without a loop can call it from a thread of its own every few milliseconds; all of these functions take the instance lock.

### Cleanup

```c
// Close and free a log instance
int dlog_fini(dlog_t *log);

// Number of currently open log instances
int dlog_opened_num(void);
```

### Signal handling

To prevent log loss on crashes and to log where the process crashed, catch the crash signals with `SA_RESETHAND`, call `dlog_flush_all_signal` and then `dlog_backtrace_signal`:

```c
#include <signal.h>

void crash_handler(int signo)
{
    dlog_flush_all_signal();                // keep the buffered lines first
    dlog_backtrace_signal(dlog_default);    // then write the stack
}

struct sigaction sa = { .sa_handler = crash_handler, .sa_flags = SA_RESETHAND };
sigaction(SIGSEGV, &sa, NULL);
sigaction(SIGBUS,  &sa, NULL);
sigaction(SIGFPE,  &sa, NULL);
sigaction(SIGILL,  &sa, NULL);
sigaction(SIGABRT, &sa, NULL);
```

The backtrace is appended to the log file without timestamps:

```
==========crash backtrace==========
./app(dlog_backtrace_signal+0x2f)[0x55d0c1a2b3ef]
./app(crash_handler+0x1a)[0x55d0c1a2a1ba]
/lib/x86_64-linux-gnu/libc.so.6(+0x42520)[0x7f3a1c842520]
./app(parse_request+0x8c)[0x55d0c1a2a48c]
./app(main+0x6b)[0x55d0c1a2a5eb]
```

The first lines are the handler itself; the crash is in the frame after the libc signal frame. Build with `-rdynamic` to get function names; `static` functions only show an address, resolve it with `addr2line -e app <address>`. A stack overflow needs an alternate signal stack (`sigaltstack`) for the handler to run at all.

`dlog_flush_all_signal` only calls `open`, `write`, `close` and `sendto`; it takes no lock and modifies nothing. So the buffered lines are written again if the process keeps running after the handler, and if another thread is logging at that moment the last line may be incomplete.

`dlog_backtrace_signal` is best effort: glibc does not guarantee `backtrace` to be async-signal-safe. dlog loads libgcc in advance and uses `backtrace_symbols_fd`, so nothing is allocated in the handler, but with a broken stack it may crash again. That is why the flush comes first.

### Flush failures

If a flush fails (disk full, permission, network error) the buffered lines are dropped so the caller never blocks, and `log->fail_count` is incremented. If rotating a file fails, the lines are still written to the old file and `log->shift_fail_count` is incremented.

### Several writers of one file

Several log instances, in one process or in several processes, can write the same file. Every flush, and every line larger than the buffer, is handed to the kernel by one `write` call in append mode, so lines of different writers are not mixed. The only exception is a short write (disk nearly full, a file size limit, an interrupted call): the rest goes out in a second call, and data of another writer may come in between. Rotation by size is protected by `flock`, so no line is lost when two writers rotate at the same time. If moving a rotated file fails, rotation stops there and nothing is overwritten.

### Exit

The `atexit` handler of dlog flushes every instance and turns the cache off, so lines logged later by other `atexit` handlers are written at once.

### Fatal callback

```c
// Called on every log_fatal invocation, e.g. to send an alert or notify a monitor.
// It is called as dlog_on_fatal("%s", message); the arguments of log_fatal are
// evaluated once, and a message longer than 4096 bytes is truncated.
extern dlog_on_fatal_cb dlog_on_fatal;

int my_alert(const char *fmt, ...)
{
    // send alert...
    return 0;
}

dlog_on_fatal = my_alert;
```

## Remote Logging

dlog supports forwarding log messages to a remote host over UDP.

Every flush is sent as one datagram of at most 65507 bytes; a single line larger than that is truncated. UDP gives no delivery or ordering guarantee.

### Option 1 — IP:port string

```c
// Pass "ip:port" as base_name: a name with a colon and without a slash is a remote
// address (use "./a:b" for a file whose name has a colon)
dlog_t *log = dlog_init("192.168.1.100:9000", DLOG_SHIFT_BY_DAY, 0, 0, 0);
```

### Option 2 — DLOG_REMOTE_LOG flag

```c
struct sockaddr_in addr = { 0 };
addr.sin_family = AF_INET;
inet_aton("192.168.1.100", &addr.sin_addr);
addr.sin_port = htons(9000);

dlog_t *log = dlog_init((const char *)&addr, DLOG_REMOTE_LOG | DLOG_SHIFT_BY_DAY, 0, 0, 0);
```

### Running the log server

```
Usage:
    -h --help
    -b --base base_name      Log file path prefix (required)
    -t --type shift_type     size / day / hour / min  (default: day)
    -s --size max_size       Max file size in bytes
    -n --num  log_num        Max number of rotated files
    -k --keep keep_time      Retention period
    -p --port port           UDP port to listen on (required)
    -l --listen ip           Local IP to listen on (default: all addresses)
    -a --addr                Prepend sender IP:port to each message
    -d --daemon              Run as a background daemon
```

```bash
# Listen on port 9000, rotate daily, keep 30 days
./dlog_server -b logs/remote -t day -p 9000 -k 30 -d
```

`dlog_server` has no authentication: anyone who can reach the port can write to the log files. Run it on a trusted network only, and use `-l` to bind an internal address.

## Log File Naming

Log files are named `<base_name><suffix>` where the suffix encodes both the time period and the rotation index:

| Shift type | Example filenames |
|------------|------------------|
| By size | `app.log`, `app.log.1`, `app.log.2` |
| By day | `app.20240115.log`, `app.20240114.log.1` |
| By hour | `app.2024011512.log` |
| By minute | `app.202401151234.log` |

A line goes to the file of the time it was logged: when a new minute, hour or day starts, the lines still in the buffer are flushed to the old file first.

## Upgrading from Older Versions

- `default_dlog` and `default_dlog_flag` are renamed to `dlog_default` and `dlog_default_flag`.
- `DLOG_USE_FORK` is removed; rotation and deletion are done in the calling thread.
- In signal handlers call `dlog_flush_all_signal()` instead of `dlog_flush_all()`.
- Expired files are found by scanning the log directory, so the first flush after upgrading removes every file of this log that is older than `keep_time`.
- `dlog_on_fatal` is called as `dlog_on_fatal("%s", message)`.
- A `base_name` is a remote address only if it has a colon and no slash.
- `dlog_set_sockfd` is removed; dlog always creates its own UDP socket.

## Performance Notes

- The 64 KB write buffer and 10 ms flush interval keep log overhead minimal for high-throughput services.
- Avoid `DLOG_NO_CACHE` in latency-sensitive paths; use `dlog_check_all()` in your event loop instead.

## License

MIT, see [LICENSE](LICENSE).
