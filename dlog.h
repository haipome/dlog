/*
 * Description: a log lib with cache, written by damon
 *     History: yang@haipo.me, 2013/05/20, created
 */

# ifndef _DLOG_H_
# define _DLOG_H_

# define __DLOG__ 1

# include <stddef.h>
# include <stdarg.h>
# include <pthread.h>
# include <time.h>
# include <sys/time.h>
# include <netinet/in.h>

/*
 * To use this log library, you have two more things need to do.
 *
 * 1. catch the SIGSEGV signal with flag SA_RESETHAND, and call dlog_flush_all_signal
 *    in the signal process function to make sure log buffer are write into file.
 *    then call dlog_backtrace_signal to log where the process crashed.
 *
 * 2. call dlog_check_all in the main loop or in timer, to help write log to file
 *    as soon as possible.
 */

enum {
    DLOG_SHIFT_BY_SIZE = 1,
    DLOG_SHIFT_BY_MIN,
    DLOG_SHIFT_BY_HOUR,
    DLOG_SHIFT_BY_DAY,
};

typedef struct {
    char                *base_name;
    char                *name;          /* log file of the lines in buffer */
    time_t              name_time;
    struct timeval      last_write;
    char                *buf;
    size_t              buf_len;
    size_t              write_len;
    int                 shift_type;
    int                 no_cache;
    int                 no_timestamp;
    size_t              max_size;
    int                 log_num;
    int                 keep_time;
    time_t              last_unlink;
    char                last_expire[16];
    time_t              time_sec;
    char                time_str[32];
    size_t              fail_count;     /* count of flush fail, the log in buffer is dropped */
    size_t              shift_fail_count; /* count of shift fail, log is still written to the old file */
    int                 remote_log;
    int                 sockfd;
    struct sockaddr_in  addr;
    pthread_mutex_t     lock;
    void                *next;
} dlog_t;


/* flags  */

/* use DLOG_NO_CACHE with flag, log will write to file immediately. */
# define DLOG_NO_CACHE      0x20000

/*
 * also set base_name as a pointer to struct sockaddr_in, log will be send to remote addr.
 * a base_name like "127.0.0.1:9000" (with ':' and without '/') is also a remote addr.
 * every flush is one udp datagram, a single line larger than 65507 bytes is truncated.
 */
# define DLOG_REMOTE_LOG    0x40000

/* don't prepend timestamp to every message */
# define DLOG_NO_TIMESTAMP  0x80000

/*
 * example:
 * dlog_init("test", DLOG_SHIFT_BY_DAY, 1000 * 1000 * 1000, 0, 30);
 * this create a dlog_t handler, which log file name start with test, max size of per
 * log file is 1G, keep log files 30 days.
 *
 * fail return NULL.
 */
dlog_t *dlog_init(const char *base_name, int flag, size_t max_size, int log_num, int keep_time);

/* log a message */
int dlog(dlog_t *log, const char *fmt, ...) __attribute__ ((format(printf, 2, 3)));
int dlogv(dlog_t *log, const char *fmt, va_list ap) __attribute__ ((format(printf, 2, 0)));

/* log to stderr */
void dlog_stderr(const char *fmt, ...) __attribute__ ((format(printf, 1, 2)));

/* log to syslog */
void dlog_syslog(const char *fmt, ...) __attribute__ ((format(printf, 1, 2)));

/* log stack backtrace */
void dlog_backtrace(dlog_t *log);

/*
 * write stack backtrace to the log file in a signal handler like SIGSEGV, call
 * it after dlog_flush_all_signal. the lines have no timestamp. if log is NULL
 * or a remote log, write to stderr.
 * it is best effort: backtrace of glibc is not async-signal-safe by the
 * standard. dlog loads libgcc in advance and uses backtrace_symbols_fd, so
 * no malloc is called here, but if the stack is broken it may crash again.
 */
void dlog_backtrace_signal(dlog_t *log);

/* check log, help write log to file as soon as possible */
void dlog_check(dlog_t *log, struct timeval *tv);
void dlog_check_all(void);

/* flush log immediately */
void dlog_flush(dlog_t *log);
void dlog_flush_all(void);

/*
 * flush all log in a signal handler like SIGSEGV. it only calls open, write,
 * close and sendto, takes no lock and modifies nothing, so:
 * 1. log is written twice if the process continue to run after the handler.
 * 2. it is best effort: if another thread is logging or calling dlog_init /
 *    dlog_fini at that moment, the last line may be incomplete.
 */
void dlog_flush_all_signal(void);

/* close a log object */
int dlog_fini(dlog_t *log);

# ifdef DLOG_SERVER
int dlog_server(dlog_t *log, char *buf, size_t size, struct sockaddr_in *addr);
# endif

/* return all opened dlog instance number */
int dlog_opened_num(void);

/*
 * dlog_default and dlog_default_flag is use for macros below.
 * dlog_default_flag is used in bits, you need initialize it like:
 *     dlog_default_flag = DLOG_FATAL | DLOG_ERROR | DLOG_INFO;
 */
extern dlog_t   *dlog_default;
extern int       dlog_default_flag;

/*
 * check a level of dlog_default_flag. the flag can be changed at any time by
 * dlog_level_up / dlog_level_down in another thread or a signal handler, so
 * it is read by an atomic load, which is still a plain load instruction.
 */
# define dlog_flag_on(level) (__atomic_load_n(&dlog_default_flag, __ATOMIC_RELAXED) & (level))

/*
 * if dlog_on_fatal is set, log_fatal call it as dlog_on_fatal("%s", message),
 * message longer than 4096 bytes is truncated.
 */
typedef int (*dlog_on_fatal_cb)(const char *fmt, ...);
extern dlog_on_fatal_cb dlog_on_fatal;

/* used by log_fatal: log to dlog_default (or syslog) and call dlog_on_fatal */
void dlog_fatal(const char *fmt, ...) __attribute__ ((format(printf, 1, 2)));

/* read flag from string like: error, info, NOTICE  DEBUG */
int dlog_read_flag(const char *str);

void dlog_level_up(void);
void dlog_level_down(void);

enum {
    DLOG_FATAL  = 0x1,
    DLOG_ERROR  = 0x2,
    DLOG_WARN   = 0x4,
    DLOG_INFO   = 0x8,
    DLOG_NOTICE = 0x10,
    DLOG_DEBUG  = 0x20,
    DLOG_TRACE  = 0x40,
    DLOG_USER1  = 0x80,
    DLOG_USER2  = 0x100,
};

# define loga(fmt, args...) do { \
    if (dlog_default) { \
        dlog(dlog_default, fmt, ##args); \
    } else { \
        dlog_syslog(fmt, ##args); \
    } \
} while (0)

# define log_vip(fmt, args...) do { \
    loga("[vip]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# define log_fatal(fmt, args...) do { \
    if (dlog_flag_on(DLOG_FATAL)) { \
        dlog_fatal("[fatal]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_error(fmt, args...) do { \
    if (dlog_flag_on(DLOG_ERROR)) { \
        loga("[error]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_warn(fmt, args...) do { \
    if (dlog_flag_on(DLOG_WARN)) { \
        loga("[warn]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_info(fmt, args...) do { \
    if (dlog_flag_on(DLOG_INFO)) { \
        loga("[info]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_notice(fmt, args...) do { \
    if (dlog_flag_on(DLOG_NOTICE)) { \
        loga("[notice]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_debug(fmt, args...) do { \
    if (dlog_flag_on(DLOG_DEBUG)) { \
        loga("[debug]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_trace(fmt, args...) do { \
    if (dlog_flag_on(DLOG_TRACE)) { \
        loga("[trace]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_user1(fmt, args...) do { \
    if (dlog_flag_on(DLOG_USER1)) { \
        loga("[user1]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_user2(fmt, args...) do { \
    if (dlog_flag_on(DLOG_USER2)) { \
        loga("[user2]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)

# define log_exception(fmt, args...) do { \
    if (dlog_flag_on(DLOG_FATAL)) { \
        loga("[fatal]%s:%i(%s): " fmt , __FILE__, __LINE__, __func__, ##args); \
        if (dlog_default) { \
            dlog_backtrace(dlog_default); \
        } \
    } \
} while (0)

# endif

