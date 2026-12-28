#pragma once

/*
 * ffplay 内核需要的最小线程与同步原语（跨平台版本），
 * 用来替换 ffplay.c 原本依赖的 SDL_thread / SDL_mutex。
 *
 * 头文件保持纯 C：ffplay_core.c 按 C 语言编译，只能看到类型和函数声明；
 * 具体实现放在 ffplay_port.cpp 里，用 C++ 标准库的
 * std::mutex / std::condition_variable / std::thread 完成，
 * 同一份代码可以在 Windows、Linux、macOS 上编译运行。
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ff_mutex / ff_cond 采用"存储区"的方式定义：
 * C 这边看不到 std::mutex 的定义，只预留一块足够大、对齐足够的原始内存，
 * ff_mutex_init / ff_cond_init 会把对象放置构造到这块内存里。
 *
 * 存储区用联合体定义：成员包含长双精度浮点和函数指针，联合体的对齐要求
 * 等于成员中最严苛的那个，满足标准库类型在各平台上的对齐需要。
 * 大小是否够用由 ffplay_port.cpp 里的编译期检查保证：
 *   Windows x64 上 std::mutex 为 80 字节、std::condition_variable 为 72 字节；
 *   Linux x64 上两者分别为 40 和 48 字节，256 字节的存储区足够覆盖。
 */
typedef struct ff_mutex {
    union {
        long double ld;
        void (*fn)(void);
        char bytes[256];
    } storage;
} ff_mutex;

typedef struct ff_cond {
    union {
        long double ld;
        void (*fn)(void);
        char bytes[256];
    } storage;
} ff_cond;

/* 线程句柄：完整定义在 ffplay_port.cpp 里，这里只对外暴露指针 */
typedef struct ff_thread ff_thread;

/*
 * 初始化互斥锁。必须在使用（加锁、等待）之前调用；
 * 存储区位于 av_mallocz 得到的内存里时也一样，因为清零的内存不能直接当作锁使用。
 */
void ff_mutex_init(ff_mutex *m);
void ff_mutex_lock(ff_mutex *m);
void ff_mutex_unlock(ff_mutex *m);

/* 初始化条件变量。ff_cond_signal 唤醒所有等待者 */
void ff_cond_init(ff_cond *c);
void ff_cond_signal(ff_cond *c);

/*
 * 等待条件变量；timeout_ms < 0 表示一直等到有信号。
 * 返回 0 表示被唤醒（也可能是虚假唤醒），-1 表示超时
 */
int ff_cond_wait(ff_cond *c, ff_mutex *m, int timeout_ms);

/*
 * 创建线程，成功返回 0 并把句柄写到 *thread，失败返回 -1。
 * 线程执行 fn(arg)，fn 的返回值被忽略
 */
int ff_thread_create(ff_thread **thread, int (*fn)(void *), void *arg);

/* 等待线程结束并释放句柄；*thread 会被置空，重复调用是安全的 */
void ff_thread_join(ff_thread **thread);

/*
 * 执行 fn(param)，保证 fn 在进程内只被有效执行一次，多个线程同时调用也安全。
 * 供进程级的一次性初始化使用（例如网络模块）
 */
void ff_call_once(void (*fn)(void *), void *param);

#ifdef __cplusplus
}
#endif
