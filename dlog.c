/*
 * Description: a log lib with cache, written by damon
 *     History: yang@haipo.me, 2013/05/20, created
 */

# undef  _FILE_OFFSET_BITS
# define _FILE_OFFSET_BITS 64

# include <stdio.h>
# include <stdint.h>
# include <string.h>
# include <stdlib.h>
# include <stdbool.h>
# include <stdarg.h>
# include <ctype.h>
# include <fcntl.h>
# include <time.h>
# include <errno.h>
# include <limits.h>
# include <unistd.h>
# include <dirent.h>
# include <inttypes.h>
# include <libgen.h>
# include <syslog.h>
# include <execinfo.h>
# include <pthread.h>
# include <sys/types.h>
# include <sys/stat.h>
# include <sys/file.h>
# include <sys/time.h>
# include <sys/socket.h>
# include <netinet/in.h>
# include <arpa/inet.h>

# include "dlog.h"

dlog_t   *dlog_default;
int       dlog_default_flag = 0xff;

dlog_on_fatal_cb dlog_on_fatal;

# define WRITE_INTERVAL_IN_USEC (10 * 1000)     /* 10 ms */
# define WRITE_BUFFER_CHECK_LEN (32 * 1024)     /* 32 KB */
# define WRITE_BUFFER_LEN       (64 * 1024)     /* 64 KB */

/* max payload of a udp datagram over ipv4: 65535 - 20 (ip header) - 8 (udp header) */
# define UDP_PAYLOAD_MAX        65507

/* enough for the longest suffix: .YYYYMMDDHHMM.log.index */
# define SUFFIX_MAX_LEN         32

/* dlog_on_fatal is called with a message no longer than this */
# define FATAL_MSG_MAX_LEN      4096

/* all opened log is in a list, visited via log_list_head, protected by list_lock */
static dlog_t *log_list_head = NULL;
static pthread_mutex_t list_lock;
static pthread_once_t  list_once = PTHREAD_ONCE_INIT;

static void dlog_atexit(void);

/*
 * all locks are error checking mutex: if the calling thread already holds the
 * lock (a signal handler interrupt dlog and then call dlog again), lock fail
 * with EDEADLK instead of deadlock.
 */
static void lock_init(pthread_mutex_t *lock)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void list_init(void)
{
    lock_init(&list_lock);
    atexit(dlog_atexit);

    /*
     * backtrace is in libgcc, which is loaded (with malloc) when first used.
     * load it now, so dlog_backtrace_signal doesn't do that in a signal handler.
     */
    void *stack[1];
    backtrace(stack, 1);
}

/* time part of log file name: YYYYMMDD[HH[MM]], return its length */
static size_t tm_stamp(char *str, size_t size, int type, const struct tm *t)
{
    int n = 0;
    switch (type) {
    case DLOG_SHIFT_BY_MIN:
        n = snprintf(str, size, "%04d%02d%02d%02d%02d",
                t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min);
        break;
    case DLOG_SHIFT_BY_HOUR:
        n = snprintf(str, size, "%04d%02d%02d%02d",
                t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_hour);
        break;
    case DLOG_SHIFT_BY_DAY:
        n = snprintf(str, size, "%04d%02d%02d",
                t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
        break;
    default:
        str[0] = 0;
        break;
    }

    return n;
}

static size_t log_stamp(char *str, size_t size, int type, time_t time)
{
    struct tm t;
    localtime_r(&time, &t);
    return tm_stamp(str, size, type, &t);
}

static void log_suffix(char *str, size_t size, int type, time_t time)
{
    size_t n = 0;
    if (type != DLOG_SHIFT_BY_SIZE) {
        str[0] = '.';
        n = 1 + log_stamp(str + 1, size - 1, type, time);
    }
    snprintf(str + n, size - n, ".log");
}

/* path of the shifted log file: name, name.1, name.2 ... */
static void shift_path(dlog_t *log, char *path, size_t size, int index)
{
    if (index) {
        snprintf(path, size, "%s.%d", log->name, index);
    } else {
        snprintf(path, size, "%s", log->name);
    }
}

static inline uint64_t timeval_diff(struct timeval *old, struct timeval *new)
{
    return (new->tv_sec - old->tv_sec) * (1000 * 1000) - (old->tv_usec - new->tv_usec);
}

/*
 * scan the log directory, remove every log file of this log whose time part
 * is not later than expire. file name: prefix.YYYYMMDD[HH[MM]].log[.index]
 */
static void inner_unlink_expire(dlog_t *log, const char *expire, size_t stamp_len)
{
    char dir[PATH_MAX];
    const char *prefix = strrchr(log->base_name, '/');
    if (prefix) {
        size_t dir_len = prefix - log->base_name + 1;
        if (dir_len >= sizeof(dir))
            return;
        memcpy(dir, log->base_name, dir_len);
        dir[dir_len] = 0;
        prefix += 1;
    } else {
        strcpy(dir, "./");
        prefix = log->base_name;
    }
    size_t prefix_len = strlen(prefix);

    DIR *dp = opendir(dir);
    if (dp == NULL)
        return;

    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        const char *s = ent->d_name;
        if (strncmp(s, prefix, prefix_len) != 0 || s[prefix_len] != '.')
            continue;

        const char *stamp = s + prefix_len + 1;
        size_t i = 0;
        while (i < stamp_len && isdigit((unsigned char)stamp[i]))
            ++i;
        if (i != stamp_len)
            continue;

        const char *tail = stamp + stamp_len;
        if (strncmp(tail, ".log", 4) != 0)
            continue;
        tail += 4;
        if (*tail) {
            if (*tail != '.' || !isdigit((unsigned char)tail[1]))
                continue;
            for (tail += 1; isdigit((unsigned char)*tail); ++tail)
                ;
            if (*tail)
                continue;
        }

        if (strncmp(stamp, expire, stamp_len) > 0)
            continue;

        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s%s", dir, s) < (int)sizeof(path))
            unlink(path);
    }
    closedir(dp);
}

static void unlink_expire(dlog_t *log, struct timeval *now)
{
    if (log->shift_type == DLOG_SHIFT_BY_SIZE || log->keep_time <= 0)
        return;

    /* check at most once per second */
    if (now->tv_sec == log->last_unlink)
        return;
    log->last_unlink = now->tv_sec;

    /*
     * expire time is keep_time min/hour/day ago by calendar, not by seconds:
     * with daylight saving time a day can have 23 or 25 hours, and an hour
     * can appear twice.
     */
    struct tm t;
    time_t now_sec = now->tv_sec;
    localtime_r(&now_sec, &t);
    char current[sizeof(log->last_expire)];
    tm_stamp(current, sizeof(current), log->shift_type, &t);

    switch (log->shift_type) {
    case DLOG_SHIFT_BY_MIN:
        t.tm_min -= log->keep_time;
        break;
    case DLOG_SHIFT_BY_HOUR:
        t.tm_hour -= log->keep_time;
        break;
    default:
        t.tm_mday -= log->keep_time;
        break;
    }
    /* only normalize the fields, the result is still a local calendar time */
    time_t expire_time = timegm(&t);
    gmtime_r(&expire_time, &t);
    char expire[sizeof(log->last_expire)];
    size_t stamp_len = tm_stamp(expire, sizeof(expire), log->shift_type, &t);

    /* never remove the log file of the current min/hour/day */
    if (strcmp(expire, current) >= 0)
        return;

    /* scan the directory only when the expire time move to a new min/hour/day */
    if (strcmp(expire, log->last_expire) == 0)
        return;
    strcpy(log->last_expire, expire);

    inner_unlink_expire(log, expire, stamp_len);
}

static char *get_log_name(dlog_t *log, struct timeval *now)
{
    char suffix[SUFFIX_MAX_LEN];
    log_suffix(suffix, sizeof(suffix), log->shift_type, now->tv_sec);
    sprintf(log->name, "%s%s", log->base_name, suffix);
    log->name_time = now->tv_sec;
    return log->name;
}

static int inner_shift_log(dlog_t *log)
{
    if (log->log_num == 1)
        return unlink(log->name);

    char path[PATH_MAX];
    char new_path[PATH_MAX];
    int  num = 0;
    int  ret = 0;
    int  i;

    if (log->log_num == 0) {
        for (i = 0; ; ++i) {
            shift_path(log, path, sizeof(path), i);
            if (access(path, F_OK) == 0) {
                ++num;
            } else {
                break;
            }
        }
    } else {
        num = log->log_num - 1;
    }

    /*
     * stop at the first failure: if file i is not moved away, moving file
     * i - 1 would replace it.
     */
    for (i = num - 1; i >= 0; --i) {
        shift_path(log, path, sizeof(path), i);
        if (access(path, F_OK) == 0) {
            shift_path(log, new_path, sizeof(new_path), i + 1);
            if (rename(path, new_path) < 0) {
                ret = -1;
                break;
            }
        }
    }

    return ret;
}

static int shift_log(dlog_t *log)
{
    if (log->max_size == 0)
        return 0;

    struct stat fs;
    if (stat(log->name, &fs) < 0) {
        if (errno == ENOENT) {
            return 0;
        } else {
            return -1;
        }
    }

    if (fs.st_size <= 0 || (uint64_t)fs.st_size < log->max_size)
        return 0;

    /*
     * another log object or another process may write the same file and
     * shift it at the same time. lock the file, and shift only if it is
     * still the file at this path and still full.
     */
    int fd = open(log->name, O_WRONLY | O_APPEND);
    if (fd < 0) {
        if (errno == ENOENT)
            return 0;
        log->shift_fail_count += 1;
        return -1;
    }
    int ret;
    do {
        ret = flock(fd, LOCK_EX);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0) {
        log->shift_fail_count += 1;
        close(fd);
        return -1;
    }

    struct stat fs_fd;
    if (fstat(fd, &fs_fd) == 0 && stat(log->name, &fs) == 0 &&
            fs_fd.st_dev == fs.st_dev && fs_fd.st_ino == fs.st_ino &&
            (uint64_t)fs.st_size >= log->max_size) {
        if (inner_shift_log(log) < 0)
            log->shift_fail_count += 1;
    }
    close(fd);

    return 0;
}

static ssize_t xwrite(int fd, const void *buf, size_t len)
{
    ssize_t nr;
    while (1) {
        nr = write(fd, buf, len);
        if ((nr < 0) && (errno == EAGAIN || errno == EINTR)) {
            continue;
        }
        return nr;
    }
}

static ssize_t write_in_full(int fd, const void *buf, size_t size)
{
    const char *p = buf;
    ssize_t total = 0;
    while (size > 0) {
        ssize_t written = xwrite(fd, p, size);
        if (written < 0)
            return -1;
        if (!written) {
            errno = ENOSPC;
            return -1;
        }
        size -= written;
        p += written;
        total += written;
    }

    return total;
}

/* caller must hold log->lock */
static int flush_log(dlog_t *log, struct timeval *now)
{
    if (log->write_len == 0)
        return 0;

    ssize_t n = 0;
    int ret_val = 0;
    if (log->remote_log) {
        if (log->sockfd < 0) {
            int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
            if (sockfd < 0) {
                ret_val = -1;
                goto end_label;
            }
            log->sockfd = sockfd;
        }
        n = sendto(log->sockfd, log->buf, log->write_len, 0, (struct sockaddr *)&log->addr, sizeof(log->addr));
        if (n < 0) {
            if (errno == EBADF)
                log->sockfd = -1;
            ret_val = -1;
            goto end_label;
        }
    } else {
        /* log->name is the file of the lines in buffer, see set_log_name */
        shift_log(log);
        unlink_expire(log, now);

        int fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT, 0664);
        if (fd < 0) {
            ret_val = -1;
            goto end_label;
        }
        n = write_in_full(fd, log->buf, log->write_len);
        if (close(fd) < 0)
            n = -1;
        if (n < 0) {
            ret_val = -1;
            goto end_label;
        }
    }

end_label:
    if (ret_val < 0)
        log->fail_count += 1;
    log->write_len = 0;
    log->last_write = *now;

    return ret_val;
}

/*
 * make log->name the file of time now, it is checked once per second. when
 * the name changes (a new min/hour/day), lines in buffer are flushed to the
 * old file first, so every line is in the file of the time it was logged.
 * caller must hold log->lock.
 */
static void set_log_name(dlog_t *log, struct timeval *now)
{
    if (now->tv_sec == log->name_time)
        return;
    log->name_time = now->tv_sec;
    if (log->shift_type == DLOG_SHIFT_BY_SIZE)
        return;

    char suffix[SUFFIX_MAX_LEN];
    log_suffix(suffix, sizeof(suffix), log->shift_type, now->tv_sec);
    char *old_suffix = log->name + strlen(log->base_name);
    if (strcmp(old_suffix, suffix) == 0)
        return;

    flush_log(log, now);
    strcpy(old_suffix, suffix);
}

/*
 * write the buffer out with async-signal-safe functions only: no shift, no
 * expire, no time function, no lock. the log object is not modified, so it
 * can be used when log->lock is not held.
 */
static void flush_raw(dlog_t *log)
{
    size_t len = log->write_len;
    if (len == 0)
        return;
    if (len > log->buf_len)
        len = log->buf_len;

    if (log->remote_log) {
        if (log->sockfd >= 0)
            sendto(log->sockfd, log->buf, len, 0, (struct sockaddr *)&log->addr, sizeof(log->addr));
    } else {
        int fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT, 0664);
        if (fd < 0)
            return;
        write_in_full(fd, log->buf, len);
        close(fd);
    }
}

static void dlog_atexit(void)
{
    /*
     * only flush, don't free: other atexit handlers and other threads which
     * are still running may log after this, and nobody will flush for them,
     * so from now on every line is written at once.
     */
    struct timeval now;
    gettimeofday(&now, NULL);

    bool locked = (pthread_mutex_lock(&list_lock) == 0);
    dlog_t *log;
    for (log = log_list_head; log; log = (dlog_t *)log->next) {
        if (pthread_mutex_lock(&log->lock) == 0) {
            log->no_cache = 1;
            flush_log(log, &now);
            pthread_mutex_unlock(&log->lock);
        }
    }
    if (locked)
        pthread_mutex_unlock(&list_lock);
}

static void *dlog_free(dlog_t *log)
{
    if (log->sockfd >= 0)
        close(log->sockfd);
    pthread_mutex_destroy(&log->lock);
    free(log->base_name);
    free(log->name);
    free(log->buf);
    free(log);

    return NULL;
}

/*
 * a name without '/' and with ':' is a remote addr like 127.0.0.1:9000.
 * return 1 if is remote addr, 0 if is a file name, -1 if is invalid.
 */
static int is_remote_log(const char *base_name, struct sockaddr_in *addr)
{
    const char *colon = strrchr(base_name, ':');
    if (colon == NULL || strchr(base_name, '/') != NULL)
        return 0;

    const char *start = base_name;
    const char *end = colon;
    while (start < end && isspace((unsigned char)*start))
        ++start;
    while (end > start && isspace((unsigned char)end[-1]))
        --end;

    char ip[64];
    size_t ip_len = end - start;
    if (ip_len == 0 || ip_len >= sizeof(ip))
        return -1;
    memcpy(ip, start, ip_len);
    ip[ip_len] = 0;

    char *port_end;
    long port = strtol(colon + 1, &port_end, 10);
    if (port_end == colon + 1)
        return -1;
    while (isspace((unsigned char)*port_end))
        ++port_end;
    if (*port_end != 0 || port <= 0 || port > UINT16_MAX)
        return -1;

    memset(addr, 0, sizeof(struct sockaddr_in));
    addr->sin_family = AF_INET;
    if (inet_aton(ip, &addr->sin_addr) == 0)
        return -1;
    addr->sin_port = htons((uint16_t)port);

    return 1;
}

dlog_t *dlog_init(const char *base_name, int flag, size_t max_size, int log_num, int keep_time)
{
    if (base_name == NULL)
        return NULL;

    int no_cache = flag & DLOG_NO_CACHE;
    flag &= ~DLOG_NO_CACHE;

    int remote_log = flag & DLOG_REMOTE_LOG;
    flag &= ~DLOG_REMOTE_LOG;

    int no_timestamp = flag & DLOG_NO_TIMESTAMP;
    flag &= ~DLOG_NO_TIMESTAMP;

    dlog_t *log = calloc(1, sizeof(dlog_t));
    if (log == NULL)
        return NULL;
    lock_init(&log->lock);
    log->sockfd = -1;

    if (remote_log) {
        log->addr = *((struct sockaddr_in *)base_name);
    } else {
        if ((remote_log = is_remote_log(base_name, &log->addr)) < 0) {
            return dlog_free(log);
        }
    }
    log->remote_log = remote_log;

    if (!remote_log) {
        if (flag < DLOG_SHIFT_BY_SIZE || flag > DLOG_SHIFT_BY_DAY)
            return dlog_free(log);
        log->base_name = strdup(base_name);
        log->name = malloc(strlen(base_name) + SUFFIX_MAX_LEN);
        if (log->base_name == NULL || log->name == NULL)
            return dlog_free(log);
    }

    /* a remote log is sent in one udp datagram per flush */
    log->buf_len = remote_log ? UDP_PAYLOAD_MAX : WRITE_BUFFER_LEN;
    log->buf = malloc(WRITE_BUFFER_LEN);
    if (log->buf == NULL)
        return dlog_free(log);

    /* create the socket now, so the first lines can be sent in a signal handler */
    if (remote_log)
        log->sockfd = socket(AF_INET, SOCK_DGRAM, 0);

    log->shift_type   = flag;
    log->no_cache     = no_cache;
    log->no_timestamp = no_timestamp;
    log->max_size     = max_size;
    log->log_num      = log_num;
    log->keep_time    = keep_time;

    struct timeval now;
    gettimeofday(&now, NULL);
    log->last_write = now;

    if (!log->remote_log) {
        int fd = open(get_log_name(log, &now), O_WRONLY | O_APPEND | O_CREAT, 0664);
        if (fd < 0)
            return dlog_free(log);
        close(fd);
    }

    pthread_once(&list_once, list_init);
    bool locked = (pthread_mutex_lock(&list_lock) == 0);
    if (log_list_head == NULL) {
        log_list_head = log;
    } else {
        dlog_t *tmp_log = log_list_head;
        while (tmp_log->next)
            tmp_log = (dlog_t *)tmp_log->next;
        tmp_log->next = (void *)log;
    }
    if (locked)
        pthread_mutex_unlock(&list_lock);

    return log;
}

/* caller must hold log->lock */
static inline void inner_dlog_check(dlog_t *log, struct timeval *now)
{
    if ((timeval_diff(&log->last_write, now) >= WRITE_INTERVAL_IN_USEC) ||
            (log->write_len >= WRITE_BUFFER_CHECK_LEN)) {
        flush_log(log, now);
    }
}

void dlog_check(dlog_t *log, struct timeval *tv)
{
    struct timeval now;
    if (tv == NULL) {
        gettimeofday(&now, NULL);
        tv = &now;
    }

    if (log) {
        if (pthread_mutex_lock(&log->lock) == 0) {
            inner_dlog_check(log, tv);
            pthread_mutex_unlock(&log->lock);
        }
        return;
    }

    pthread_once(&list_once, list_init);
    bool locked = (pthread_mutex_lock(&list_lock) == 0);
    for (log = log_list_head; log; log = (dlog_t *)log->next) {
        if (pthread_mutex_lock(&log->lock) == 0) {
            if (log->write_len)
                inner_dlog_check(log, tv);
            pthread_mutex_unlock(&log->lock);
        }
    }
    if (locked)
        pthread_mutex_unlock(&list_lock);
}

void dlog_check_all(void)
{
    dlog_check(NULL, NULL);
}

static void timeval_str(char *str, size_t size, struct timeval *tv)
{
    struct tm t;
    localtime_r(&tv->tv_sec, &t);
    snprintf(str, size, "%04d-%02d-%02d %02d:%02d:%02d.%06d",
            t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour,
            t.tm_min, t.tm_sec, (int)tv->tv_usec);
}

/* time str is cached in log object, localtime is called once per second */
static void update_time_str(dlog_t *log, struct timeval *tv)
{
    if (tv->tv_sec == log->time_sec && log->time_str[0]) {
        snprintf(log->time_str + 20, sizeof(log->time_str) - 20, "%06d", (int)tv->tv_usec);
    } else {
        timeval_str(log->time_str, sizeof(log->time_str), tv);
        log->time_sec = tv->tv_sec;
    }
}

/*
 * format a log line (without the ending '\n') to buf, return the length of
 * the line like snprintf: the line is complete only if return value < size.
 */
static ssize_t format_line(dlog_t *log, char *buf, size_t size, int err, const char *fmt, va_list ap)
{
    size_t n = 0;
    int ret;

    /*
     * err is the errno of the caller of dlog. %m in fmt prints errno, which
     * may have been changed by a flush or a shift before this.
     */
    errno = err;

    if (!log->no_timestamp) {
        ret = snprintf(buf, size, "[%s] ", log->time_str);
        if (ret < 0)
            return -1;
        n = ret;
    }

    va_list cap;
    va_copy(cap, ap);
    if (n < size) {
        ret = vsnprintf(buf + n, size - n, fmt, cap);
    } else {
        ret = vsnprintf(NULL, 0, fmt, cap);
    }
    va_end(cap);
    if (ret < 0)
        return -1;

    return n + ret;
}

/*
 * write a line which is larger than the buffer to log file directly. len is
 * the length of the line returned by format_line. the whole line is written
 * by one write, so it is not mixed with lines of other processes.
 */
static int write_big_line(dlog_t *log, struct timeval *now, size_t len, int err, const char *fmt, va_list ap)
{
    /* get the line ready first: if this fails, the log files are not touched */
    char *line = malloc(len + 1);
    if (line == NULL) {
        log->fail_count += 1;
        return -2;
    }
    if (format_line(log, line, len + 1, err, fmt, ap) != (ssize_t)len) {
        free(line);
        log->fail_count += 1;
        return -2;
    }
    line[len] = '\n';

    shift_log(log);
    unlink_expire(log, now);

    ssize_t n = -1;
    int fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT, 0664);
    if (fd >= 0) {
        n = write_in_full(fd, line, len + 1);
        if (close(fd) < 0)
            n = -1;
    }
    free(line);
    if (n < 0) {
        log->fail_count += 1;
        return -2;
    }

    return 0;
}

/* caller must hold log->lock */
static int inner_dlog(dlog_t *log, int err, const char *fmt, va_list ap)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    if (!log->no_timestamp)
        update_time_str(log, &now);
    if (!log->remote_log)
        set_log_name(log, &now);

    if (log->write_len >= log->buf_len)
        flush_log(log, &now);

    size_t cache_len = log->buf_len - log->write_len;
    ssize_t n = format_line(log, log->buf + log->write_len, cache_len, err, fmt, ap);
    if (n < 0)
        return -1;

    if ((size_t)n >= cache_len && log->write_len) {
        /* not enough space left, flush and try again with the whole buffer */
        flush_log(log, &now);
        cache_len = log->buf_len;
        n = format_line(log, log->buf, cache_len, err, fmt, ap);
        if (n < 0)
            return -1;
    }

    if ((size_t)n >= cache_len) {
        /* the line is larger than the whole buffer */
        if (!log->remote_log)
            return write_big_line(log, &now, n, err, fmt, ap);

        /* a udp datagram can't be larger, the line is truncated */
        log->buf[log->buf_len - 1] = '\n';
        log->write_len = log->buf_len;
        flush_log(log, &now);
        return 0;
    }

    log->write_len += n;
    log->buf[log->write_len] = '\n';
    log->write_len += 1;

    if (log->no_cache)
        flush_log(log, &now);
    else
        inner_dlog_check(log, &now);

    return 0;
}

int dlogv(dlog_t *log, const char *fmt, va_list ap)
{
    if (!log || !fmt)
        return -1;

    /* errno of the caller is used by %m, and is not changed by dlog */
    int err = errno;
    int ret = -1;
    if (pthread_mutex_lock(&log->lock) == 0) {
        ret = inner_dlog(log, err, fmt, ap);
        pthread_mutex_unlock(&log->lock);
    }
    errno = err;

    return ret;
}

int dlog(dlog_t *log, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int ret = dlogv(log, fmt, ap);
    va_end(ap);

    return ret;
}

void dlog_stderr(const char *fmt, ...)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    char str[64];
    timeval_str(str, sizeof(str), &now);
    fprintf(stderr, "[%s] ", str);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
}

static void dlog_vsyslog(const char *fmt, va_list ap)
{
    char exe_path[PATH_MAX];
    ssize_t ret = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (ret < 0)
        ret = 0;
    exe_path[ret] = 0;

    openlog(basename(exe_path), LOG_PERROR | LOG_PID, LOG_DAEMON);
    vsyslog(LOG_INFO, fmt, ap);
    closelog();
}

void dlog_syslog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    dlog_vsyslog(fmt, ap);
    va_end(ap);
}

void dlog_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (dlog_default) {
        dlogv(dlog_default, fmt, ap);
    } else {
        dlog_vsyslog(fmt, ap);
    }
    va_end(ap);

    if (dlog_on_fatal) {
        char msg[FATAL_MSG_MAX_LEN];
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        dlog_on_fatal("%s", msg);
    }
}

void dlog_backtrace(dlog_t *log)
{
    void *stack[64];
    char **symbols;
    int size, i, j;

    size = backtrace(stack, 64);
    symbols = backtrace_symbols(stack, size);
    if (symbols == NULL)
        return;
    if (size == 1) {
        free(symbols);
        return;
    }

    dlog(log, "%s", "==========backtrace=start==========");
    for (i = 1, j = 0; i < size; ++i, ++j) {
        dlog(log, "%2d %s", j, symbols[i]);
    }
    dlog(log, "%s", "===========backtrace=end===========");
    free(symbols);
}

void dlog_backtrace_signal(dlog_t *log)
{
    static const char head[] = "==========crash backtrace==========\n";
    void *stack[64];
    int size = backtrace(stack, 64);

    int fd = -1;
    if (log && !log->remote_log)
        fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT, 0664);
    if (fd < 0) {
        write_in_full(STDERR_FILENO, head, sizeof(head) - 1);
        backtrace_symbols_fd(stack, size, STDERR_FILENO);
        return;
    }

    write_in_full(fd, head, sizeof(head) - 1);
    backtrace_symbols_fd(stack, size, fd);
    close(fd);
}

# ifdef DLOG_SERVER
static int inner_dlog_server(dlog_t *log, char *buf, size_t size, struct sockaddr_in *addr)
{
    struct timeval now;
    gettimeofday(&now, NULL);

    set_log_name(log, &now);
    shift_log(log);
    unlink_expire(log, &now);

    int fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT, 0664);
    if (fd < 0)
        return -2;

    ssize_t n;
    if (addr) {
        char addr_str[30];
        int len = snprintf(addr_str, sizeof(addr_str), "[%s:%u]\n", \
                inet_ntoa(addr->sin_addr), ntohs(addr->sin_port));
        n = write_in_full(fd, addr_str, len);
        if (n < 0) {
            /* keep the errno of write for the caller */
            int err = errno;
            close(fd);
            errno = err;
            return -3;
        }
    }
    n = write_in_full(fd, buf, size);
    if (n < 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -4;
    }
    if (close(fd) < 0)
        return -5;

    return 0;
}

int dlog_server(dlog_t *log, char *buf, size_t size, struct sockaddr_in *addr)
{
    if (log->remote_log)
        return -1;
    if (pthread_mutex_lock(&log->lock) != 0)
        return -1;
    int ret = inner_dlog_server(log, buf, size, addr);
    pthread_mutex_unlock(&log->lock);

    return ret;
}
# endif

int dlog_fini(dlog_t *log)
{
    if (log == NULL)
        return -1;

    pthread_once(&list_once, list_init);
    bool locked = (pthread_mutex_lock(&list_lock) == 0);
    bool found = false;
    if (log == log_list_head) {
        log_list_head = (dlog_t *)log->next;
        found = true;
    } else {
        dlog_t *tmp_log = log_list_head;
        while (tmp_log) {
            if (tmp_log->next == log) {
                tmp_log->next = log->next;
                found = true;
                break;
            }
            tmp_log = (dlog_t *)tmp_log->next;
        }
    }
    if (locked)
        pthread_mutex_unlock(&list_lock);
    if (!found)
        return -1;

    if (log == dlog_default)
        dlog_default = NULL;

    struct timeval now;
    gettimeofday(&now, NULL);

    if (pthread_mutex_lock(&log->lock) == 0) {
        flush_log(log, &now);
        pthread_mutex_unlock(&log->lock);
    }
    dlog_free(log);

    return 0;
}

static char *strtolower(char *str)
{
    char *s = str;
    while (*s) {
        if (*s >= 'A' && *s <= 'Z')
            *s += ('a' - 'A');
        ++s;
    }

    return str;
}

int dlog_read_flag(const char *str)
{
    if (str == NULL)
        return 0;

    int flag = 0;
    char *s = strdup(str);
    if (s == NULL)
        return -1;

    char *save = NULL;
    char *f = strtok_r(s, "\r\n\t ,", &save);
    while (f != NULL) {
        strtolower(f);
        if (strcmp(f, "fatal") == 0)
            flag |= DLOG_FATAL;
        else if (strcmp(f, "error") == 0)
            flag |= DLOG_ERROR;
        else if (strcmp(f, "warn") == 0)
            flag |= DLOG_WARN;
        else if (strcmp(f, "info") == 0)
            flag |= DLOG_INFO;
        else if (strcmp(f, "notice") == 0)
            flag |= DLOG_NOTICE;
        else if (strcmp(f, "debug") == 0)
            flag |= DLOG_DEBUG;
        else if (strcmp(f, "trace") == 0)
            flag |= DLOG_TRACE;
        else if (strcmp(f, "user1") == 0)
            flag |= DLOG_USER1;
        else if (strcmp(f, "user2") == 0)
            flag |= DLOG_USER2;
        f = strtok_r(NULL, "\r\n\t ,", &save);
    }
    free(s);

    return flag;
}

int dlog_opened_num(void)
{
    pthread_once(&list_once, list_init);
    bool locked = (pthread_mutex_lock(&list_lock) == 0);
    int n = 0;
    dlog_t *log = log_list_head;
    while (log) {
        n += 1;
        log = log->next;
    }
    if (locked)
        pthread_mutex_unlock(&list_lock);

    return n;
}

/*
 * compare and swap: if several threads change the level at the same time,
 * every call still changes one level.
 */
void dlog_level_up(void)
{
    int flag = __atomic_load_n(&dlog_default_flag, __ATOMIC_RELAXED);
    while (1) {
        int i;
        for (i = 0; i <= 8; ++i) {
            if ((flag & (0x1 << i)) == 0)
                break;
        }
        if (i > 8)
            return;
        if (__atomic_compare_exchange_n(&dlog_default_flag, &flag, flag | (0x1 << i),
                    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

void dlog_level_down(void)
{
    int flag = __atomic_load_n(&dlog_default_flag, __ATOMIC_RELAXED);
    while (1) {
        int i;
        for (i = 8; i >= 0; --i) {
            if (flag & (0x1 << i))
                break;
        }
        if (i < 0)
            return;
        if (__atomic_compare_exchange_n(&dlog_default_flag, &flag, flag & ~(0x1 << i),
                    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

static void flush_one(dlog_t *log, struct timeval *now)
{
    if (pthread_mutex_lock(&log->lock) == 0) {
        flush_log(log, now);
        pthread_mutex_unlock(&log->lock);
    } else {
        /* this thread already holds the lock: called in signal handler */
        flush_raw(log);
    }
}

void dlog_flush(dlog_t *log)
{
    struct timeval now;
    gettimeofday(&now, NULL);

    if (log) {
        flush_one(log, &now);
        return;
    }

    pthread_once(&list_once, list_init);
    bool locked = (pthread_mutex_lock(&list_lock) == 0);
    for (log = log_list_head; log; log = (dlog_t *)log->next) {
        flush_one(log, &now);
    }
    if (locked)
        pthread_mutex_unlock(&list_lock);
}

void dlog_flush_all(void)
{
    dlog_flush(NULL);
}

void dlog_flush_all_signal(void)
{
    /*
     * no lock and nothing is modified: pthread functions are not
     * async-signal-safe, and the crashed thread may hold any of the locks.
     */
    dlog_t *log;
    for (log = log_list_head; log; log = (dlog_t *)log->next) {
        flush_raw(log);
    }
}

