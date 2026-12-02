/*
 * Description: self-checking test of dlog, run in a temp directory
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdbool.h>
# include <stdatomic.h>
# include <errno.h>
# include <error.h>
# include <fcntl.h>
# include <unistd.h>
# include <signal.h>
# include <pthread.h>
# include <sys/stat.h>
# include <sys/wait.h>
# include <sys/resource.h>
# include <sys/socket.h>
# include <arpa/inet.h>

# include "dlog.h"

static int check_fail;

# define CHECK(cond) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        check_fail += 1; \
    } \
} while (0)

static bool exist(const char *path)
{
    return access(path, F_OK) == 0;
}

static void touch(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT, 0664);
    if (fd < 0)
        error(1, errno, "create %s fail", path);
    close(fd);
}

static char *read_file(const char *path, size_t *size)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL)
        return NULL;
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    rewind(fp);
    char *data = malloc(len + 1);
    if (fread(data, 1, len, fp) != (size_t)len)
        error(1, errno, "read %s fail", path);
    data[len] = 0;
    fclose(fp);
    if (size)
        *size = len;
    return data;
}

static int count_lines(const char *data, const char *contain)
{
    int n = 0;
    const char *p = data;
    while ((p = strstr(p, contain)) != NULL) {
        n += 1;
        p += strlen(contain);
    }
    return n;
}

/* [YYYY-mm-dd HH:MM:SS.uuuuuu] */
static bool is_timestamp(const char *s)
{
    const char *fmt = "[dddd-dd-dd dd:dd:dd.dddddd] ";
    size_t i;
    for (i = 0; fmt[i]; ++i) {
        if (fmt[i] == 'd') {
            if (s[i] < '0' || s[i] > '9')
                return false;
        } else if (s[i] != fmt[i]) {
            return false;
        }
    }
    return true;
}

static void day_name(char *name, size_t size, const char *base, time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(name, size, "%s.%04d%02d%02d.log", base, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static void min_name(char *name, size_t size, const char *base, time_t t, const char *tail)
{
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(name, size, "%s.%04d%02d%02d%02d%02d.log%s", base,
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tail);
}

static void test_basic(void)
{
    printf("test_basic\n");
    CHECK(dlog_read_flag("fatal, error debug, info, USER1") == (DLOG_FATAL | DLOG_ERROR | DLOG_DEBUG | DLOG_INFO | DLOG_USER1));

    dlog_t *lp = dlog_init("basic", DLOG_SHIFT_BY_DAY, 0, 0, 0);
    CHECK(lp != NULL);
    CHECK(dlog_opened_num() == 1);
    dlog_default = lp;
    dlog_default_flag = DLOG_FATAL | DLOG_ERROR | DLOG_INFO;

    log_info("hello %d", 1);
    log_debug("not logged");
    log_error("world");
    log_exception("with backtrace");
    dlog_flush_all();

    char name[256];
    day_name(name, sizeof(name), "basic", time(NULL));
    char *data = read_file(name, NULL);
    CHECK(data != NULL);
    if (data) {
        CHECK(is_timestamp(data));
        CHECK(strstr(data, "[info]test.c:") && strstr(data, "(test_basic): hello 1\n"));
        CHECK(strstr(data, "(test_basic): world\n"));
        CHECK(strstr(data, "not logged") == NULL);
        CHECK(strstr(data, "backtrace=start") && strstr(data, "backtrace=end"));
        free(data);
    }

    /* a name with both ':' and '/' is a file, ip:port is remote, others with ':' are invalid */
    dlog_t *lp2 = dlog_init("./a:b", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
    CHECK(lp2 != NULL && lp2->remote_log == 0);
    CHECK(exist("a:b.log"));
    CHECK(dlog_init("a:b", DLOG_SHIFT_BY_SIZE, 0, 0, 0) == NULL);
    CHECK(dlog_init("127.0.0.1:70000", DLOG_SHIFT_BY_SIZE, 0, 0, 0) == NULL);
    CHECK(dlog_fini(lp2) == 0);

    /* fini reset dlog_default */
    CHECK(dlog_fini(lp) == 0);
    CHECK(dlog_default == NULL);
    CHECK(dlog_opened_num() == 0);
}

static void test_big_line(void)
{
    printf("test_big_line\n");
    dlog_t *lp = dlog_init("big", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
    size_t len = 200 * 1000;
    char *msg = malloc(len + 1);
    memset(msg, 'x', len);
    msg[len] = 0;

    dlog(lp, "before");
    dlog(lp, "%s", msg);
    dlog(lp, "after");
    /* larger than the space left, but fit in the buffer after flush */
    msg[40 * 1000] = 0;
    dlog(lp, "%s", msg);
    dlog(lp, "%s", msg);
    dlog_fini(lp);

    size_t size;
    char *data = read_file("big.log", &size);
    CHECK(data != NULL);
    if (data) {
        size_t line = strlen("[2000-01-01 00:00:00.000000] ") + 1;
        CHECK(size == (line + 6) + (line + len) + (line + 5) + 2 * (line + 40 * 1000));
        CHECK(count_lines(data, "\n") == 5);
        char *p = strstr(data, "before\n");
        CHECK(p && is_timestamp(p + 7) && p[7 + line - 1] == 'x');
        CHECK(strstr(data, "x\n[") != NULL && strstr(data, "] after\n") != NULL);
        free(data);
    }
    free(msg);
}

static void test_shift_by_size(void)
{
    printf("test_shift_by_size\n");
    dlog_t *lp = dlog_init("size", DLOG_SHIFT_BY_SIZE | DLOG_NO_CACHE, 1000, 3, 0);
    CHECK(lp != NULL);
    int i;
    for (i = 0; i < 200; ++i)
        dlog(lp, "line %04d %s", i, "0123456789012345678901234567890123456789");
    dlog_fini(lp);

    CHECK(exist("size.log") && exist("size.log.1") && exist("size.log.2"));
    CHECK(!exist("size.log.3"));
    char *data = read_file("size.log", NULL);
    CHECK(data && strstr(data, "line 0199"));
    free(data);
    struct stat fs;
    CHECK(stat("size.log.1", &fs) == 0 && fs.st_size >= 1000 && fs.st_size < 1200);
}

static void test_expire(void)
{
    printf("test_expire\n");
    mkdir("exp", 0775);
    time_t now = time(NULL);
    char name[256];
    char keep1[256], keep2[256], other[256];
    int i;

    /* old files, include which a process miss when it was not running */
    for (i = 2; i <= 200; ++i) {
        min_name(name, sizeof(name), "exp/min", now - i * 60, "");
        touch(name);
    }
    min_name(name, sizeof(name), "exp/min", now - 50 * 60, ".1");
    touch(name);
    min_name(name, sizeof(name), "exp/min", now - 50 * 60, ".12");
    touch(name);
    min_name(keep1, sizeof(keep1), "exp/min", now - 60, "");
    touch(keep1);
    /* not log file of this log */
    min_name(keep2, sizeof(keep2), "exp/minute", now - 100 * 60, "");
    touch(keep2);
    day_name(other, sizeof(other), "exp/min", now - 100 * 86400);
    touch(other);
    touch("exp/min.notes.log");
    touch("exp/min.200001010000.log.bak");

    dlog_t *lp = dlog_init("exp/min", DLOG_SHIFT_BY_MIN, 0, 0, 2);
    CHECK(lp != NULL);
    dlog(lp, "hello");
    dlog_flush(lp);
    /* the minute may change during the test */
    time_t end = time(NULL);

    int left = 0;
    for (i = 2; i <= 200; ++i) {
        min_name(name, sizeof(name), "exp/min", now - i * 60, "");
        if (exist(name))
            left += 1;
    }
    CHECK(left == 0);
    min_name(name, sizeof(name), "exp/min", now - 50 * 60, ".1");
    CHECK(!exist(name));
    min_name(name, sizeof(name), "exp/min", now - 50 * 60, ".12");
    CHECK(!exist(name));
    CHECK(exist(keep1) || end / 60 != now / 60);
    CHECK(exist(keep2) && exist(other));
    CHECK(exist("exp/min.notes.log") && exist("exp/min.200001010000.log.bak"));
    min_name(name, sizeof(name), "exp/min", end, "");
    CHECK(exist(name));
    dlog_fini(lp);
}

static void test_time_boundary(void)
{
    printf("test_time_boundary\n");
    dlog_t *lp = dlog_init("edge", DLOG_SHIFT_BY_MIN, 0, 0, 0);
    char now_name[256], old_name[256];
    strcpy(now_name, lp->name);
    min_name(old_name, sizeof(old_name), "edge", time(NULL) - 60, "");

    /* a line was logged in the last minute and is still in buffer */
    dlog(lp, "old line");
    lp->last_write.tv_sec += 3600;
    strcpy(lp->name, old_name);
    lp->name_time = 0;

    /* the minute may change while the line is logged */
    char before_name[256], after_name[256];
    min_name(before_name, sizeof(before_name), "edge", time(NULL), "");
    dlog(lp, "new line");
    min_name(after_name, sizeof(after_name), "edge", time(NULL), "");
    strcpy(now_name, lp->name);
    CHECK(strcmp(now_name, before_name) == 0 || strcmp(now_name, after_name) == 0);
    dlog_fini(lp);

    char *data = read_file(old_name, NULL);
    CHECK(data && count_lines(data, "] old line\n") == 1 && count_lines(data, "new line") == 0);
    free(data);
    data = read_file(now_name, NULL);
    CHECK(data && count_lines(data, "] new line\n") == 1 && count_lines(data, "old line") == 0);
    free(data);
}

/* expire at the end of daylight saving time: a day of 25 hours, an hour twice */
static void test_expire_dst(void)
{
    printf("test_expire_dst\n");
    mkdir("dst", 0775);
    setenv("TZ", "America/New_York", 1);
    tzset();

    /* 2025-11-02 23:05 EST, 24 hours ago is 00:05 EDT of the same day */
    struct timeval tv = { 1762142700, 0 };
    touch("dst/day.20251102.log");
    touch("dst/day.20251101.log");
    touch("dst/day.20251031.log");
    dlog_t *lp = dlog_init("dst/day", DLOG_SHIFT_BY_DAY, 0, 0, 1);
    dlog(lp, "hello");
    dlog_check(lp, &tv);
    CHECK(exist("dst/day.20251102.log"));
    CHECK(!exist("dst/day.20251101.log") && !exist("dst/day.20251031.log"));
    dlog_fini(lp);

    /* 2025-11-02 01:30 EST, one hour ago is 01:30 EDT, the same hour by name */
    tv.tv_sec = 1762065000;
    touch("dst/hour.2025110201.log");
    touch("dst/hour.2025110200.log");
    lp = dlog_init("dst/hour", DLOG_SHIFT_BY_HOUR, 0, 0, 1);
    dlog(lp, "hello");
    dlog_check(lp, &tv);
    CHECK(exist("dst/hour.2025110201.log"));
    CHECK(!exist("dst/hour.2025110200.log"));
    dlog_fini(lp);

    unsetenv("TZ");
    tzset();
}

# define SAME_THREAD 4
# define SAME_LINE   400

static void *same_writer(void *arg)
{
    /* every thread has its own log object of the same file */
    dlog_t *lp = dlog_init("same/log", DLOG_SHIFT_BY_SIZE | DLOG_NO_CACHE, 512, 0, 0);
    long id = (long)arg;
    int i;
    for (i = 0; i < SAME_LINE; ++i)
        dlog(lp, "same thread %ld line %d end", id, i);
    dlog_fini(lp);
    return NULL;
}

static void test_same_path(void)
{
    printf("test_same_path\n");
    mkdir("same", 0775);
    pthread_t tid[SAME_THREAD];
    long i;
    for (i = 0; i < SAME_THREAD; ++i)
        pthread_create(&tid[i], NULL, same_writer, (void *)i);
    for (i = 0; i < SAME_THREAD; ++i)
        pthread_join(tid[i], NULL);

    int total = 0;
    for (i = 0; ; ++i) {
        char name[64];
        if (i)
            snprintf(name, sizeof(name), "same/log.log.%ld", i);
        else
            snprintf(name, sizeof(name), "same/log.log");
        char *data = read_file(name, NULL);
        if (data == NULL)
            break;
        total += count_lines(data, " end\n");
        free(data);
    }
    CHECK(total == SAME_THREAD * SAME_LINE);
}

static void test_fail_count(void)
{
    printf("test_fail_count\n");

    /* write fail: the log file is /dev/full */
    if (symlink("/dev/full", "full.log") == 0) {
        dlog_t *lp = dlog_init("full", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
        CHECK(lp != NULL);
        dlog(lp, "small line");
        dlog_flush(lp);
        CHECK(lp->fail_count == 1);

        size_t len = 80 * 1024;
        char *msg = malloc(len + 1);
        memset(msg, 'x', len);
        msg[len] = 0;
        CHECK(dlog(lp, "%s", msg) < 0);
        CHECK(lp->fail_count == 2);
        free(msg);
        dlog_fini(lp);
    }

    /*
     * shift fail: sf.log.1 can't be moved to sf.log.2, so sf.log must not be
     * moved to sf.log.1, which would replace it.
     */
    mkdir("sf.log.2", 0775);
    touch("sf.log.2/file");
    FILE *fp = fopen("sf.log.1", "w");
    fprintf(fp, "old archive\n");
    fclose(fp);
    dlog_t *lp = dlog_init("sf", DLOG_SHIFT_BY_SIZE | DLOG_NO_CACHE, 100, 3, 0);
    int i;
    for (i = 0; i < 10; ++i)
        dlog(lp, "line %d 0123456789012345678901234567890123456789", i);
    CHECK(lp->shift_fail_count > 0 && lp->fail_count == 0);
    dlog_fini(lp);
    char *data = read_file("sf.log", NULL);
    CHECK(data && count_lines(data, "] line ") == 10);
    free(data);
    data = read_file("sf.log.1", NULL);
    CHECK(data && strcmp(data, "old archive\n") == 0);
    free(data);
}

/* %m prints the errno of the caller, even if dlog flushes or shifts before format */
static void test_errno(void)
{
    printf("test_errno\n");
    size_t len = 80 * 1024;
    char *msg = malloc(len + 1);
    memset(msg, 'x', len);
    msg[len] = 0;

    /* the file is full: the next flush shifts it, which changes errno */
    FILE *fp = fopen("errno.log", "w");
    fprintf(fp, "%01000d\n", 0);
    fclose(fp);
    dlog_t *lp = dlog_init("errno", DLOG_SHIFT_BY_SIZE, 1000, 0, 0);

    /* a big line when there is a line in buffer: flush, shift, then format again */
    dlog(lp, "in buffer");
    lp->last_write.tv_sec += 3600;
    errno = EACCES;
    CHECK(dlog(lp, "big %m %s", msg) == 0);
    CHECK(errno == EACCES);

    /* a line which doesn't fit in the space left: flush, then format again */
    msg[40 * 1024] = 0;
    dlog(lp, "%s", msg);
    lp->last_write.tv_sec += 3600;
    fp = fopen("errno.log", "a");
    fprintf(fp, "%01000d\n", 0);
    fclose(fp);
    errno = EACCES;
    CHECK(dlog(lp, "medium %m %s", msg) == 0);
    CHECK(errno == EACCES);
    CHECK(lp->fail_count == 0);
    dlog_fini(lp);

    int found = 0;
    int i;
    for (i = 0; i < 8; ++i) {
        char name[64];
        if (i)
            snprintf(name, sizeof(name), "errno.log.%d", i);
        else
            snprintf(name, sizeof(name), "errno.log");
        char *data = read_file(name, NULL);
        if (data == NULL)
            break;
        found += count_lines(data, "] big Permission denied xxx");
        found += count_lines(data, "] medium Permission denied xxx");
        CHECK(strstr(data, "No such file") == NULL);
        free(data);
    }
    CHECK(found == 2);
    free(msg);
}

# define BIG_PROCESS 4
# define BIG_LINE    40
# define BIG_LEN     (80 * 1024)

/* several processes write big lines to one file, every line must be complete */
static void test_big_line_multi_process(void)
{
    printf("test_big_line_multi_process\n");
    fflush(stdout);
    pid_t pid[BIG_PROCESS];
    int i;
    for (i = 0; i < BIG_PROCESS; ++i) {
        pid[i] = fork();
        if (pid[i] < 0)
            error(1, errno, "fork fail");
        if (pid[i] == 0) {
            dlog_t *lp = dlog_init("bigmp", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
            char *msg = malloc(BIG_LEN + 1);
            memset(msg, 'a' + i, BIG_LEN);
            msg[BIG_LEN] = 0;
            int j;
            for (j = 0; j < BIG_LINE; ++j)
                dlog(lp, "%s", msg);
            dlog_fini(lp);
            _exit(0);
        }
    }
    for (i = 0; i < BIG_PROCESS; ++i) {
        int status = 0;
        waitpid(pid[i], &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    char *data = read_file("bigmp.log", NULL);
    CHECK(data != NULL);
    if (data == NULL)
        return;
    int total = 0, bad = 0;
    char *line = data;
    char *end;
    while ((end = strchr(line, '\n')) != NULL) {
        total += 1;
        if (end - line != 29 + BIG_LEN || !is_timestamp(line)) {
            bad += 1;
        } else {
            const char *p;
            for (p = line + 29; p < end && *p == line[29]; ++p)
                ;
            if (p != end)
                bad += 1;
        }
        line = end + 1;
    }
    CHECK(total == BIG_PROCESS * BIG_LINE);
    CHECK(bad == 0);
    CHECK(*line == 0);
    free(data);
}

static void log_at_exit(void)
{
    log_info("from atexit");
}

/* a atexit handler registered before dlog_init runs after the flush of dlog */
static void test_atexit(void)
{
    printf("test_atexit\n");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0)
        error(1, errno, "fork fail");
    if (pid == 0) {
        atexit(log_at_exit);
        dlog_default = dlog_init("atexit", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
        dlog_default_flag = DLOG_INFO;
        log_info("from main");
        dlog_default->last_write.tv_sec += 3600;
        fclose(stdout);
        exit(0);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char *data = read_file("atexit.log", NULL);
    CHECK(data && count_lines(data, "): from main\n") == 1);
    CHECK(data && count_lines(data, "): from atexit\n") == 1);
    free(data);
}

# define THREAD_NUM  4
# define THREAD_LINE 20000

static dlog_t *mt_log[2];
static atomic_int mt_running;

static void *mt_writer(void *arg)
{
    long id = (long)arg;
    int i;
    for (i = 0; i < THREAD_LINE; ++i) {
        dlog(mt_log[0], "day thread %ld line %d end", id, i);
        dlog(mt_log[1], "size thread %ld line %d end", id, i);
    }
    return NULL;
}

static void *mt_checker(void *arg)
{
    (void)arg;
    while (mt_running) {
        dlog_check_all();
        dlog_flush_all();
        time_t now = time(NULL);
        struct tm *t = localtime(&now);     /* disturb static buffer of libc */
        (void)t;
    }
    return NULL;
}

static void check_mt_file(const char *path, const char *tag)
{
    char *data = read_file(path, NULL);
    CHECK(data != NULL);
    if (data == NULL)
        return;

    int total = 0, bad = 0;
    char *line = data;
    char *end;
    while ((end = strchr(line, '\n')) != NULL) {
        *end = 0;
        long id;
        int n;
        char name[16];
        if (!is_timestamp(line) || sscanf(line + 29, "%15s thread %ld line %d end", name, &id, &n) != 3 ||
                strcmp(name, tag) != 0 || strcmp(end - 4, " end") != 0) {
            bad += 1;
        }
        total += 1;
        line = end + 1;
    }
    CHECK(bad == 0);
    CHECK(total == THREAD_NUM * THREAD_LINE);
    CHECK(*line == 0);
    free(data);
}

static void test_multi_thread(void)
{
    printf("test_multi_thread\n");
    mkdir("mt", 0775);
    mt_log[0] = dlog_init("mt/day", DLOG_SHIFT_BY_DAY, 0, 0, 3);
    mt_log[1] = dlog_init("mt/size", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
    CHECK(mt_log[0] && mt_log[1]);

    pthread_t writer[THREAD_NUM], checker;
    mt_running = 1;
    pthread_create(&checker, NULL, mt_checker, NULL);
    long i;
    for (i = 0; i < THREAD_NUM; ++i)
        pthread_create(&writer[i], NULL, mt_writer, (void *)i);
    for (i = 0; i < THREAD_NUM; ++i)
        pthread_join(writer[i], NULL);
    mt_running = 0;
    pthread_join(checker, NULL);
    time_t end = time(NULL);
    CHECK(mt_log[0]->fail_count == 0 && mt_log[1]->fail_count == 0);
    dlog_fini(mt_log[0]);
    dlog_fini(mt_log[1]);

    char name[256];
    day_name(name, sizeof(name), "mt/day", end);
    check_mt_file(name, "day");
    check_mt_file("mt/size.log", "size");
}

static pthread_barrier_t level_barrier;

static void *level_up_once(void *arg)
{
    (void)arg;
    pthread_barrier_wait(&level_barrier);
    dlog_level_up();
    return NULL;
}

static void *level_changer(void *arg)
{
    (void)arg;
    int i;
    for (i = 0; i < 20000; ++i) {
        dlog_level_down();
        dlog_level_up();
    }
    return NULL;
}

/* change the level in one thread while another thread is logging */
static void test_level(void)
{
    printf("test_level\n");
    dlog_default_flag = DLOG_FATAL | DLOG_ERROR;
    dlog_level_up();
    CHECK(dlog_default_flag == (DLOG_FATAL | DLOG_ERROR | DLOG_WARN));
    dlog_level_down();
    dlog_level_down();
    CHECK(dlog_default_flag == DLOG_FATAL);

    /* several threads change the level at the same time: every call counts */
    int round, bad = 0;
    for (round = 0; round < 2000; ++round) {
        dlog_default_flag = DLOG_FATAL;
        pthread_t up[4];
        int t;
        pthread_barrier_init(&level_barrier, NULL, 4);
        for (t = 0; t < 4; ++t)
            pthread_create(&up[t], NULL, level_up_once, NULL);
        for (t = 0; t < 4; ++t)
            pthread_join(up[t], NULL);
        pthread_barrier_destroy(&level_barrier);
        if (dlog_default_flag != (DLOG_FATAL | DLOG_ERROR | DLOG_WARN | DLOG_INFO | DLOG_NOTICE))
            bad += 1;
    }
    CHECK(bad == 0);

    dlog_t *lp = dlog_init("level", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
    dlog_default = lp;
    dlog_default_flag = DLOG_FATAL | DLOG_ERROR | DLOG_WARN | DLOG_INFO;
    pthread_t tid;
    pthread_create(&tid, NULL, level_changer, NULL);
    int i;
    for (i = 0; i < 20000; ++i) {
        log_error("error %d", i);
        log_info("info %d", i);
    }
    pthread_join(tid, NULL);
    CHECK(dlog_default_flag == (DLOG_FATAL | DLOG_ERROR | DLOG_WARN | DLOG_INFO));
    dlog_fini(lp);

    char *data = read_file("level.log", NULL);
    CHECK(data && count_lines(data, "): error ") == 20000);
    free(data);
}

static int fatal_called;
static char fatal_msg[256];

static int on_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(fatal_msg, sizeof(fatal_msg), fmt, ap);
    va_end(ap);
    fatal_called += 1;
    return 0;
}

static void test_fatal(void)
{
    printf("test_fatal\n");
    dlog_t *lp = dlog_init("fatal", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
    dlog_default = lp;
    dlog_default_flag = DLOG_FATAL;
    dlog_on_fatal = on_fatal;

    int i = 0;
    log_fatal("value %d", i++);
    CHECK(i == 1);
    CHECK(fatal_called == 1);
    CHECK(strstr(fatal_msg, "[fatal]test.c:") && strstr(fatal_msg, "(test_fatal): value 0"));
    dlog_on_fatal = NULL;
    dlog_fini(lp);

    char *data = read_file("fatal.log", NULL);
    CHECK(data && count_lines(data, "(test_fatal): value 0\n") == 1);
    free(data);
}

static void on_signal(int signo)
{
    (void)signo;
    dlog_flush_all_signal();
}

static void test_signal_flush(void)
{
    printf("test_signal_flush\n");
    dlog_t *lp = dlog_init("signal", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
    dlog_flush(lp);
    dlog(lp, "in buffer");
    lp->last_write.tv_sec += 3600;      /* make sure it stay in buffer */

    char *data = read_file("signal.log", NULL);
    CHECK(data && data[0] == 0);
    free(data);

    signal(SIGUSR1, on_signal);
    raise(SIGUSR1);
    signal(SIGUSR1, SIG_DFL);

    data = read_file("signal.log", NULL);
    CHECK(data && count_lines(data, "] in buffer\n") == 1);
    free(data);

    /* the signal flush modifies nothing, so the line is written again later */
    CHECK(lp->write_len != 0);
    dlog_fini(lp);
    data = read_file("signal.log", NULL);
    CHECK(data && count_lines(data, "] in buffer\n") == 2);
    free(data);
}

static void on_crash(int signo)
{
    (void)signo;
    dlog_flush_all_signal();
    dlog_backtrace_signal(dlog_default);
}

__attribute__ ((noinline)) void crash_here(volatile int *p)
{
    *p = 1;
}

static void test_crash(void)
{
    printf("test_crash\n");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0)
        error(1, errno, "fork fail");
    if (pid == 0) {
        struct rlimit no_core = { 0, 0 };
        setrlimit(RLIMIT_CORE, &no_core);
        dlog_default = dlog_init("crash", DLOG_SHIFT_BY_SIZE, 0, 0, 0);
        dlog_default_flag = DLOG_INFO;
        log_info("before crash");
        dlog_default->last_write.tv_sec += 3600;

        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_crash;
        sa.sa_flags = SA_RESETHAND;
        sigaction(SIGSEGV, &sa, NULL);
        crash_here(NULL);
        _exit(0);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);

    char *data = read_file("crash.log", NULL);
    CHECK(data != NULL);
    if (data) {
        char *line = strstr(data, "): before crash\n");
        char *head = strstr(data, "==========crash backtrace==========\n");
        CHECK(line && head && line < head);
        CHECK(head && strstr(head, "crash_here"));
        CHECK(head && strstr(head, "main"));
        free(data);
    }
}

static void test_remote(void)
{
    printf("test_remote\n");
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t addr_len = sizeof(addr);
    int rcvbuf = 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    struct timeval timeout = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
            getsockname(fd, (struct sockaddr *)&addr, &addr_len) < 0) {
        error(1, errno, "bind fail");
    }

    char name[64];
    snprintf(name, sizeof(name), "127.0.0.1:%u", ntohs(addr.sin_port));
    dlog_t *lp = dlog_init(name, DLOG_SHIFT_BY_SIZE, 0, 0, 0);
    CHECK(lp != NULL && lp->remote_log == 1);

    size_t len = 100 * 1000;
    char *msg = malloc(len + 1);
    char *buf = malloc(len);
    memset(msg, 'x', len);
    msg[len] = 0;

    /* flush in signal handler before any normal flush */
    dlog(lp, "first");
    signal(SIGUSR1, on_signal);
    raise(SIGUSR1);
    signal(SIGUSR1, SIG_DFL);
    ssize_t first = recv(fd, buf, len, 0);
    CHECK(first == 29 + 6 && memcmp(buf + 29, "first\n", 6) == 0);
    dlog_flush(lp);
    first = recv(fd, buf, len, 0);
    CHECK(first == 29 + 6);

    dlog(lp, "small");
    dlog(lp, "%s", msg);
    dlog_flush(lp);
    CHECK(lp->fail_count == 0);

    /* the small line is flushed first, then the big line is truncated into one datagram */
    ssize_t n = recv(fd, buf, len, 0);
    CHECK(n == 29 + 6 && memcmp(buf + 29, "small\n", 6) == 0);
    n = recv(fd, buf, len, 0);
    CHECK(n == 65507);
    CHECK(n > 0 && is_timestamp(buf) && buf[n - 2] == 'x' && buf[n - 1] == '\n');

    dlog_fini(lp);
    close(fd);
    free(msg);
    free(buf);
}

int main(void)
{
    char dir[] = "/tmp/dlog_test_XXXXXX";
    if (mkdtemp(dir) == NULL || chdir(dir) < 0)
        error(1, errno, "create temp dir fail");
    printf("run in %s\n", dir);

    /* must be the first: the child must call atexit before any dlog_init */
    test_atexit();
    test_basic();
    test_big_line();
    test_shift_by_size();
    test_expire();
    test_expire_dst();
    test_same_path();
    test_fail_count();
    test_errno();
    test_big_line_multi_process();
    test_time_boundary();
    test_multi_thread();
    test_level();
    test_fatal();
    test_signal_flush();
    test_crash();
    test_remote();

    if (check_fail) {
        printf("%d check fail\n", check_fail);
        return 1;
    }
    printf("all pass\n");

    return 0;
}
