# 从零实现一个 C 日志库：dlog 设计解析

2013 年，我刚参加工作不久，在项目里用过几个开源日志库之后，决定自己动手写一个。这个库叫 dlog，今天回头来看看它的设计思路。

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
    int              use_fork;    // 是否用子进程做轮转
    int              no_cache;    // 是否每次立即写盘
    size_t           max_size;    // 单文件大小上限
    int              log_num;     // 保留的历史文件数
    int              keep_time;   // 文件保留时长
    int              remote_log;  // 是否发往远端
    int              sockfd;      // UDP socket fd
    struct sockaddr_in addr;      // 远端地址
    pthread_mutex_t  lock;        // 保护缓冲区的互斥锁
    void            *next;        // 链表，串联所有实例
} dlog_t;
```

所有打开的实例通过链表串联，由全局的 `log_list_head` 指针管理，这样 `dlog_flush_all` 和 `dlog_check_all` 只需要遍历一次就能操作所有实例。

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

对实时性要求极高的场景，可以开启 `DLOG_NO_CACHE` 标志，每次写完立刻刷盘，代价是性能下降。

## 日志写入的细节

每次调用 `dlog()` 时，核心逻辑在 `inner_dlog` 里：

```c
static int inner_dlog(dlog_t *log, const char *fmt, va_list ap)
{
    // 1. 先写时间戳进 buf
    // 2. vsnprintf 写消息进 buf
    // 3. 如果 buf 不够，先 flush，再用 fopen/vfprintf 直接写大消息
    // 4. 末尾追加 \n
    // 5. 视 no_cache 决定是否立即 flush
}
```

有一个容易被忽视的细节：当消息太大超出缓冲区剩余空间时，代码没有粗暴截断，而是先把已有内容刷盘，再用 `fopen`/`vfprintf` 把超大消息完整写出去。这保证了日志内容不丢失。

另一个细节是 `va_copy`：

```c
va_list cap;
va_copy(cap, ap);
ret = vsnprintf(p, cache_len, fmt, cap);
va_end(cap);
```

`vsnprintf` 调用后 `va_list` 的状态是未定义的，如果后续还需要用原始参数（比如上面说的超大消息 fallback），必须提前用 `va_copy` 复制一份。这是 C 可变参数编程里的常见陷阱。

## 时间戳的一个小优化

日志的时间戳格式是 `2024-01-15 12:34:56.789012`，精确到微秒。为了避免每条日志都调用 `localtime`，`timeval_str` 做了一个秒级缓存：

```c
static char str[64];
static time_t last_sec;

if (tv->tv_sec == last_sec) {
    // 只更新微秒部分，从 str[20] 开始写
    snprintf(str + 20, sizeof(str) - 20, "%06d", (int)tv->tv_usec);
} else {
    // 重新格式化完整时间字符串
    struct tm *t = localtime(&tv->tv_sec);
    snprintf(str, sizeof(str), "%04d-%02d-%02d ...", ...);
    last_sec = tv->tv_sec;
}
```

同一秒内的日志只需重新格式化微秒那 6 位，`localtime` 只在秒发生变化时才调用。

## 日志轮转

日志轮转支持四种策略：

| 策略 | 触发时机 | 文件名示例 |
|------|----------|-----------|
| `DLOG_SHIFT_BY_SIZE` | 文件达到 max_size | `app.log`, `app.log.1`, `app.log.2` |
| `DLOG_SHIFT_BY_DAY`  | 按天 | `app.20240115.log` |
| `DLOG_SHIFT_BY_HOUR` | 按小时 | `app.2024011512.log` |
| `DLOG_SHIFT_BY_MIN`  | 按分钟 | `app.202401151234.log` |

按时间轮转时，旧文件名自带日期，天然有序，不需要额外重命名。按大小轮转时，则通过滚动索引后缀来保留历史：`app.log` → `app.log.1` → `app.log.2`……

文件过期删除同理，按时间周期检查，到期的直接 `unlink`。

## fork 卸载：把重活交给子进程

轮转和删除文件可能涉及大量 `rename`/`unlink`，阻塞主进程。开启 `DLOG_USE_FORK` 后，这些工作会 `fork` 出子进程来做：

```c
if (log->use_fork) {
    if (fork() == 0) {
        inner_shift_log(log, now);
        _exit(0);
    }
} else {
    inner_shift_log(log, now);
}
```

子进程做完就退出，主进程继续跑，不感知延迟。代价是多一次 `fork` 的开销，以及需要 `signal(SIGCHLD, SIG_IGN)` 避免僵尸进程。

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
    if (default_dlog_flag & DLOG_ERROR) { \
        loga("[error]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
    } \
} while (0)
```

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

配套的 `dlog_server` 是一个独立的 UDP 守护进程，接收并落盘远端发来的日志，支持 `-d` 后台运行、`-a` 记录发送方地址等选项。

## 信号处理与安全退出

缓冲区里的日志在程序崩溃时有丢失的风险。dlog 注册了 `atexit` 钩子，正常退出时自动刷盘。对于 `SIGSEGV` 这类异常退出，头文件里给出了建议的处理方式：

```c
void sigsegv_handler(int signo)
{
    dlog_flush_all();
}

struct sigaction sa = { .sa_handler = sigsegv_handler, .sa_flags = SA_RESETHAND };
sigaction(SIGSEGV, &sa, NULL);
```

`SA_RESETHAND` 让信号处理完后恢复默认行为（进程终止），不会无限递归。

## 使用起来是什么感觉

```c
#include "dlog.h"

int main(void)
{
    dlog_t *log = dlog_init("logs/app", DLOG_SHIFT_BY_DAY, 0, 0, 30);
    default_dlog = log;
    default_dlog_flag = DLOG_FATAL | DLOG_ERROR | DLOG_WARN | DLOG_INFO;

    log_info("server started, pid=%d", getpid());
    log_error("connect failed: %s", strerror(errno));
    log_fatal("out of memory");

    return 0;
}
```

编译只需要：

```bash
gcc -o app main.c dlog.c -rdynamic -lpthread
```

没有额外依赖，两个文件直接带走。

## 一些遗留的问题

现在回看，代码里有几处值得改进的地方：

**线程安全不完整。** `dlog_init` 和 `dlog_fini` 操作全局链表时没有加锁，多线程同时调用会有竞争。`dlog_check` / `dlog_flush` 也没有持 `log->lock`，与写日志的线程并发运行存在数据竞争。

**`DLOG_REMOTE_LOG` 的 API 设计**。把 `struct sockaddr_in *` 强转成 `const char *` 再传给 `dlog_init`，虽然内部能正确解析，但后来还是加了 IP:port 字符串的方式，直觉上更清晰。

**静态 buffer 的隐性依赖。** `log_suffix` 和 `timeval_str` 返回的是指向静态 buffer 的指针，调用之间不能有交错。目前靠调用路径都在锁内来保证，但这是个隐性约定，换个人维护容易踩坑。

这些是经验积累之后才能意识到的问题，写代码本来就是一个不断发现、不断改进的过程。

## 代码在这里

```
dlog.h          — 公开头文件，类型定义、宏、API 声明
dlog.c          — 库实现
dlog_server.c   — 独立的 UDP 日志接收服务
test.c          — 功能测试示例
makefile        — 构建脚本
```

如果你在写 C 的后台服务，需要一个轻量、够用的日志方案，可以直接把 `dlog.h` 和 `dlog.c` 复制进项目用。
