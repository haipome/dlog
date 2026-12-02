# 从零实现一个 C 日志库：dlog 设计解析

2013 年，我刚参加工作不久，在项目里用过几个开源日志库之后，决定自己动手写一个。这个库叫 dlog，今天回头来看看它的设计思路。2026 年底我又把代码整理了一遍，修掉了一些当年没有意识到的问题，文中的代码以整理之后的版本为准，具体改了什么放在文章最后说。

## 为什么要自己写

现成的方案很多，log4c、zlog、syslog……但用下来总有些不顺手的地方：有的太重，有的配置繁琐，有的在高并发场景下性能不够理想。我想要的是一个轻量、够用、方便集成进现有 C 项目的日志库，就几个源文件，编译进去就能用。

于是就有了 dlog。

## 整体架构

dlog 的核心是一个 `dlog_t` 结构体，代表一个日志实例：

```c
typedef struct {
    char            *base_name;   // 日志文件前缀
    char            *name;        // 当前实际文件名
    char            *buf;         // 写缓冲区
    size_t           buf_len;     // 缓冲区总大小
    size_t           write_len;   // 已写入缓冲区的字节数
    int              shift_type;  // 轮转策略
    int              no_cache;    // 是否每次立即写盘
    size_t           max_size;    // 单文件大小上限
    int              log_num;     // 保留的历史文件数
    int              keep_time;   // 文件保留时长
    time_t           time_sec;    // 时间戳缓存对应的秒
    char             time_str[32];// 时间戳缓存
    size_t           fail_count;  // 刷盘失败的次数
    int              remote_log;  // 是否发往远端
    int              sockfd;      // UDP socket fd
    struct sockaddr_in addr;      // 远端地址
    pthread_mutex_t  lock;        // 保护缓冲区的互斥锁
    void            *next;        // 链表，串联所有实例
} dlog_t;
```

所有打开的实例通过链表串联，由全局的 `log_list_head` 指针管理，这样 `dlog_flush_all` 和 `dlog_check_all` 只需要遍历一次就能操作所有实例。链表由一把全局的锁保护，每个实例的缓冲区由实例自己的锁保护。

## 核心设计：带缓冲的写入

直接每条日志都 `write` 到文件性能很差，尤其在高吞吐服务里，日志本身会成为瓶颈。dlog 的解法是维护一个 **64 KB 的内存缓冲区**，日志先写进去，满足条件时才刷盘：

```c
#define WRITE_INTERVAL_IN_USEC (10 * 1000)   /* 10 ms */
#define WRITE_BUFFER_CHECK_LEN (32 * 1024)   /* 32 KB */
#define WRITE_BUFFER_LEN       (64 * 1024)   /* 64 KB */
```

触发刷盘的条件有两个，满足其一即可：

1. 距上次写盘已过去 10 ms
2. 缓冲区已用超过 32 KB

这个策略把大量分散的小 `write` 合并成一次大写，减少系统调用次数，对 I/O 密集型服务效果明显。

dlog 没有后台线程，检查只发生在下一次写日志的时候，所以程序写完一批日志之后如果空闲下来，最后几行会一直留在缓冲区里。解决办法是在主循环或者定时器里调用 `dlog_check_all`，它会把超过 10 ms 没有写盘的实例刷掉。

刷盘失败的时候（比如磁盘满了或者没有权限），缓冲区里的内容会被丢弃，写日志的线程不会被阻塞，失败的次数记在 `fail_count` 里。

对实时性要求极高的场景，可以开启 `DLOG_NO_CACHE` 标志，每次写完立刻刷盘，代价是性能下降。

## 日志写入的细节

每次调用 `dlog()` 时，核心逻辑在 `inner_dlog` 里：

```c
static int inner_dlog(dlog_t *log, const char *fmt, va_list ap)
{
    // 1. 把时间戳和消息格式化到 buf 的剩余空间里
    // 2. 如果剩余空间不够，先 flush，再用整个 buf 重新格式化一次
    // 3. 如果整个 buf 都放不下，临时分配一块内存，格式化后直接写文件
    // 4. 末尾追加 \n
    // 5. 视 no_cache 决定是否立即 flush
}
```

有一个容易被忽视的细节：当消息太大、缓冲区的剩余空间放不下时，代码没有直接截断，而是先把已有内容刷盘再重试一次，连整个缓冲区都放不下的超大消息则临时分配一块刚好够用的内存，格式化之后用一次 `write` 完整地写到文件里，这保证了日志内容不丢失，多个进程写同一个文件时一行日志中间也不会插进别的进程的内容。远端日志是例外，一次刷盘对应一个 UDP 包，超过包大小上限的消息只能截断。

另一个细节是 `va_copy`：

```c
va_list cap;
va_copy(cap, ap);
ret = vsnprintf(buf + n, size - n, fmt, cap);
va_end(cap);
```

`vsnprintf` 调用后 `va_list` 的状态是未定义的，而同一组参数后面可能还要再用（重试，或者上面说的超大消息重新格式化），所以每次格式化都要先用 `va_copy` 复制一份，用完再 `va_end`。这是 C 可变参数编程里的常见陷阱。

## 时间戳的一个小优化

日志的时间戳格式是 `2024-01-15 12:34:56.789012`，精确到微秒。为了避免每条日志都调用 `localtime_r`，每个实例里缓存了上一次格式化的结果：

```c
if (tv->tv_sec == log->time_sec && log->time_str[0]) {
    // 只更新微秒部分，从 time_str[20] 开始写
    snprintf(log->time_str + 20, sizeof(log->time_str) - 20, "%06d", (int)tv->tv_usec);
} else {
    // 重新格式化完整时间字符串
    timeval_str(log->time_str, sizeof(log->time_str), tv);
    log->time_sec = tv->tv_sec;
}
```

同一秒内的日志只需重新格式化微秒那 6 位，`localtime_r` 只在秒发生变化时才调用。缓存放在实例里而不是静态变量里，是因为锁是每个实例一把，静态变量会被属于不同实例的线程同时改写。

## 日志轮转

日志轮转支持四种策略：

| 策略 | 触发时机 | 文件名示例 |
|------|----------|-----------|
| `DLOG_SHIFT_BY_SIZE` | 文件达到 max_size | `app.log`, `app.log.1`, `app.log.2` |
| `DLOG_SHIFT_BY_DAY`  | 按天 | `app.20240115.log` |
| `DLOG_SHIFT_BY_HOUR` | 按小时 | `app.2024011512.log` |
| `DLOG_SHIFT_BY_MIN`  | 按分钟 | `app.202401151234.log` |

按时间轮转时，旧文件名自带日期，天然有序，不需要额外重命名。一行日志写进哪个文件由它产生的时间决定，进入新的一分钟、一小时或者一天时，缓冲区里还没有刷盘的日志会先写进旧文件。按大小轮转时，则通过滚动索引后缀来保留历史：`app.log` → `app.log.1` → `app.log.2`……

过期删除只对按时间轮转的日志生效。每当保留期的边界进入新的一分钟、一小时或者一天，dlog 就扫描一次日志所在的目录，把文件名里的时间早于保留期的文件全部 `unlink` 掉。保留期按日历计算而不是按秒数倒推，因为有夏令时的时区里一天可能是 23 或者 25 个小时，按 86400 秒倒推会在夏令时结束的那一天把当天的文件算成过期。用扫描目录的办法而不是按文件名去删某一个文件，是为了把进程没有运行的那段时间留下来的文件也清理掉。

## 去掉的功能：用子进程做轮转

最初的版本有一个 `DLOG_USE_FORK` 标志，开启之后轮转和删除文件的工作会 `fork` 出一个子进程去做，本意是不让 `rename` 和 `unlink` 阻塞主进程。现在这个功能已经删掉了，轮转和删除都在写日志的线程里直接完成，原因有三个。

第一，`fork` 本身并不便宜，进程占用的内存越大，复制页表的开销就越大，而 `rename` 和 `unlink` 在现在的文件系统上通常很快，为它们单独起一个进程不划算。

第二，多线程程序 `fork` 出来的子进程只能安全地调用 async-signal-safe 的函数，而轮转的代码里用了 `localtime` 和 `snprintf`，如果 `fork` 的那一刻别的线程正好持有 libc 内部的锁，子进程就会一直卡住。

第三，它要求调用方执行 `signal(SIGCHLD, SIG_IGN)`，否则会留下僵尸进程，一个日志库不应该对调用方的信号处理提这种要求。

## 九个日志级别

```c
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
```

级别用 bitmask 表示，可以同时开启任意组合，也可以在运行时动态调整：

```c
dlog_level_up();    // 开启下一个级别
dlog_level_down();  // 关闭最高级别
```

每个级别对应一个宏，自动注入文件名、行号、函数名：

```c
#define log_error(fmt, args...) do { \
    if (dlog_default_flag & DLOG_ERROR) { \
        loga("[error]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)
```

这些宏把日志写到全局变量 `dlog_default` 指向的实例，`dlog_default` 为空时写到 syslog。

用 `do { } while (0)` 包裹是标准写法，保证宏在任何 `if`/`else` 分支里都能正确展开。在函数声明处加了 `__attribute__ ((format(printf, 2, 3)))`，编译器会像检查 `printf` 一样检查格式字符串，编译期就能发现格式错误。

还有一个特殊的 `log_exception`，在打印 fatal 级别日志的同时，自动调用 `dlog_backtrace` 输出完整调用栈：

```
[2024-01-15 12:34:56.789012] ==========backtrace=start==========
[2024-01-15 12:34:56.789013]  0 ./test(func_b+0x1a)
[2024-01-15 12:34:56.789014]  1 ./test(func_a+0x9)
[2024-01-15 12:34:56.789015]  2 ./test(main+0x6b)
[2024-01-15 12:34:56.789016] ===========backtrace=end===========
```

这在排查崩溃时非常有用，需要编译时加 `-rdynamic` 才能看到符号名。

## 远端 UDP 日志

有些场景下日志不落本地，而是集中发往一台日志服务器。dlog 支持把日志通过 UDP 发出去：

```c
// 方式一：直接写 IP:port 字符串
dlog_t *log = dlog_init("192.168.1.100:9000", DLOG_SHIFT_BY_DAY, 0, 0, 0);

// 方式二：传入 sockaddr_in
struct sockaddr_in addr = { 0 };
addr.sin_family = AF_INET;
inet_aton("192.168.1.100", &addr.sin_addr);
addr.sin_port = htons(9000);
dlog_t *log = dlog_init((const char *)&addr, DLOG_REMOTE_LOG | DLOG_SHIFT_BY_DAY, 0, 0, 0);
```

名字里有冒号并且没有斜杠的会被当成远端地址。每次刷盘发出一个 UDP 包，所以远端日志的缓冲区上限是 65507 字节，也就是一个 UDP 包能装下的最大数据，单条消息超过这个长度会被截断。UDP 不保证送达也不保证顺序，适合丢几条也没有关系的日志。

配套的 `dlog_server` 是一个独立的 UDP 守护进程，接收并落盘远端发来的日志，支持 `-d` 后台运行、`-a` 记录发送方地址等选项。它没有任何鉴权，只应该在可信的内网里使用，可以用 `-l` 指定监听的内网地址。

## 信号处理与安全退出

缓冲区里的日志在程序崩溃时有丢失的风险。dlog 注册了 `atexit` 钩子，正常退出时自动刷盘，这个钩子只刷盘、不释放实例，并且把所有实例改成每行直接写盘，所以其他 `atexit` 回调和还在运行的线程在它之后再写日志既安全也不会丢。对于 `SIGSEGV` 这类异常退出，需要在信号处理函数里调用 `dlog_flush_all_signal`：

```c
void sigsegv_handler(int signo)
{
    dlog_flush_all_signal();
}

struct sigaction sa = { .sa_handler = sigsegv_handler, .sa_flags = SA_RESETHAND };
sigaction(SIGSEGV, &sa, NULL);
```

`SA_RESETHAND` 让信号处理完后恢复默认行为（进程终止），不会无限递归。

信号处理函数里能安全调用的函数很少，`localtime`、`snprintf`、`malloc` 都不在其中，而且崩溃可能正好发生在某个线程持有日志锁的时候。所以 `dlog_flush_all_signal` 只做 `open`、`write`、`close` 三件事，把缓冲区写到当前的日志文件里，不做轮转，不加锁，也不修改实例的任何状态。代价是它只能尽力而为：如果别的线程正好在写这个缓冲区，最后一行可能不完整；如果进程在信号处理之后继续运行，这些日志还会被正常的刷盘再写一遍。普通的 `dlog_flush_all` 会加锁，用在正常的流程里。

刷盘只能保住崩溃之前的日志，看不出程序崩溃在哪个函数里，所以还有一个 `dlog_backtrace_signal`，在信号处理函数里接着刷盘调用，把崩溃时的调用栈写进日志文件：

```c
void crash_handler(int signo)
{
    dlog_flush_all_signal();                // 先保住已有的日志
    dlog_backtrace_signal(dlog_default);    // 再写调用栈
}
```

前面的 `dlog_backtrace` 不能用在这里，因为它调用的 `backtrace_symbols` 会 `malloc`，而堆被写坏正是崩溃最常见的原因之一。`dlog_backtrace_signal` 用的是 `backtrace_symbols_fd`，它不分配内存，直接把符号写到文件描述符里。它同样只能尽力而为，glibc 并不保证 `backtrace` 可以在信号处理函数里安全调用，dlog 能做的是在初始化时提前把它依赖的库加载好。两个调用的顺序不能反过来：栈本身被写坏的时候取调用栈可能再崩溃一次，进程会直接退出，先刷盘才能保证已有的日志不丢。

## 使用起来是什么感觉

```c
#include "dlog.h"

int main(void)
{
    dlog_t *log = dlog_init("logs/app", DLOG_SHIFT_BY_DAY, 0, 0, 30);
    dlog_default = log;
    dlog_default_flag = DLOG_FATAL | DLOG_ERROR | DLOG_WARN | DLOG_INFO;

    log_info("server started, pid=%d", getpid());
    log_error("connect failed: %s", strerror(errno));
    log_fatal("out of memory");

    return 0;
}
```

编译只需要：

```bash
gcc -o app main.c dlog.c -rdynamic -pthread
```

没有额外依赖，两个文件直接带走。

## 2026 年改了什么

2026 年底整理代码的时候，修掉了下面这些问题。

**线程安全不完整。** 最初只有写日志的路径加了锁，`dlog_init` 和 `dlog_fini` 操作全局链表时没有加锁，`dlog_check` 和 `dlog_flush` 也不持有实例的锁，和写日志的线程并发运行时存在数据竞争。现在这些路径都加了锁。

**静态 buffer。** `log_suffix` 和 `timeval_str` 原来返回的是指向静态 buffer 的指针，内部还调用了同样使用静态存储的 `localtime`。我原以为调用路径都在锁内就没有问题，但锁是每个实例一把，两个实例在两个线程里同时刷盘的时候，文件名和时间戳会互相覆盖，业务代码在别的线程里调用 `localtime` 也会造成同样的问题。现在统一改成了 `localtime_r`，buffer 由调用方传入或者放在实例里。

**过期删除会漏删。** 原来的实现每隔一个周期检查一次，每次只删除恰好到期的那一个时间段的文件，进程停机或者长时间没有日志的时候，被跳过的时间段就再也不会被删除。按分钟轮转时，即使一直在写日志，也会因为检查的间隔略大于一分钟而周期性地漏掉文件。现在改成了前面说的扫描目录的办法。

**信号处理函数里的刷盘不安全。** 原来建议在 `SIGSEGV` 的处理函数里调用 `dlog_flush_all`，但它会调用 `localtime` 这类不能在信号处理函数里使用的函数，如果崩溃正好发生在这些函数内部，进程会卡死而不是崩溃退出。现在有了专门的 `dlog_flush_all_signal`。

**一些小问题。** `dlog_backtrace` 没有释放 `backtrace_symbols` 返回的内存；`log_fatal` 会把参数求值两次；远端日志一次刷盘的数据可能超过 UDP 包的上限，导致整批丢失；进程退出时释放了实例，但全局的默认实例指针还指向它。另外 `default_dlog` 和 `default_dlog_flag` 改名为 `dlog_default` 和 `dlog_default_flag`，对外的变量和函数现在全部以 `dlog` 开头。

**多个写入方同时轮转会丢日志。** 多个实例或者多个进程写同一个文件、又按大小轮转的时候，各方会同时判断文件已满，再各自去重命名同一组历史文件，后面的重命名会覆盖前面的。现在轮转前先用 `flock` 锁住日志文件，拿到锁之后再检查一次文件是不是还需要轮转。

还有一处没有改，就是 **`DLOG_REMOTE_LOG` 的 API 设计**。把 `struct sockaddr_in *` 强转成 `const char *` 再传给 `dlog_init`，虽然内部能正确解析，但并不直观，后来加的 IP:port 字符串的方式更清晰，这个接口现在仍然保留着。

这些是经验积累之后才能意识到的问题，写代码本来就是一个不断发现、不断改进的过程。

## 代码在这里

```
dlog.h          — 公开头文件，类型定义、宏、API 声明
dlog.c          — 库实现
dlog_server.c   — 独立的 UDP 日志接收服务
test.c          — 自检测试，用 make test 运行
makefile        — 构建脚本
```

如果你在写 C 的后台服务，需要一个轻量、够用的日志方案，可以直接把 `dlog.h` 和 `dlog.c` 复制进项目用。
