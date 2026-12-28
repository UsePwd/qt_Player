/*
 * ffplay_port 的实现：用 C++ 标准库实现线程和同步原语，跨平台。
 * 接口的说明见 ffplay_port.h。
 */

#include "ffplay_port.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>

/* 编译期检查：C 头文件里预留的存储区必须装得下、对齐得了标准库的实现。
 * 某个平台不满足时编译直接报错，而不是留到运行时才出问题。 */
static_assert(sizeof(ff_mutex) >= sizeof(std::mutex), "ff_mutex storage too small");
static_assert(sizeof(ff_cond) >= sizeof(std::condition_variable), "ff_cond storage too small");
static_assert(alignof(ff_mutex) >= alignof(std::mutex), "ff_mutex alignment too small");
static_assert(alignof(ff_cond) >= alignof(std::condition_variable), "ff_cond alignment too small");

/* 存储区 → 对象：存储区只是一块满足对齐要求的原始内存，init 时放置构造过才有效。
 * 通过其中的字节数组取地址，得到的是普通指针，可以直接转换成目标类型 */
static std::mutex *as_mutex(ff_mutex *m)
{
    return reinterpret_cast<std::mutex *>(m->storage.bytes);
}

static std::condition_variable *as_cond(ff_cond *c)
{
    return reinterpret_cast<std::condition_variable *>(c->storage.bytes);
}

void ff_mutex_init(ff_mutex *m)
{
    /* 放置构造。std::mutex 析构是空的，不需要提供 destroy 接口 */
    new (static_cast<void *>(m->storage.bytes)) std::mutex;
}

void ff_mutex_lock(ff_mutex *m)
{
    as_mutex(m)->lock();
}

void ff_mutex_unlock(ff_mutex *m)
{
    as_mutex(m)->unlock();
}

void ff_cond_init(ff_cond *c)
{
    new (static_cast<void *>(c->storage.bytes)) std::condition_variable;
}

void ff_cond_signal(ff_cond *c)
{
    /* 唤醒所有等待者，与之前 Windows 实现里 WakeAllConditionVariable 的行为一致 */
    as_cond(c)->notify_all();
}

int ff_cond_wait(ff_cond *c, ff_mutex *m, int timeout_ms)
{
    /*
     * 调用方（C 代码）的模式是：先 ff_mutex_lock，再 ff_cond_wait，最后 ff_mutex_unlock。
     * 所以这里必须用 adopt_lock 接管"已经持有的锁"，绝不能重新加锁
     * （std::mutex 不可重入，同一线程再锁一次会抛异常导致进程退出）；
     * 返回前用 release() 放弃所有权、保持加锁状态，让调用方照常解锁。
     * 这与 Windows 版 SleepConditionVariableSRW 的行为一致：被唤醒或超时返回时锁已被重新持有。
     */
    std::unique_lock<std::mutex> lock(*as_mutex(m), std::adopt_lock);
    if (timeout_ms < 0) {
        as_cond(c)->wait(lock);
        lock.release();
        return 0;
    }
    /* cv_status 定义在 std 命名空间里，不是 condition_variable 的成员 */
    const bool timeout = as_cond(c)->wait_for(lock, std::chrono::milliseconds(timeout_ms)) == std::cv_status::timeout;
    lock.release();
    return timeout ? -1 : 0;
}

struct ff_thread {
    std::thread thread;
};

int ff_thread_create(ff_thread **thread, int (*fn)(void *), void *arg)
{
    ff_thread *t = new (std::nothrow) ff_thread;
    if (!t)
        return -1;
    try {
        /* fn 的返回值被 std::thread 丢弃，与之前的行为一致 */
        t->thread = std::thread(fn, arg);
    } catch (...) {
        /* 创建线程失败（比如系统资源不足）时抛异常，转成返回 -1 */
        delete t;
        return -1;
    }
    *thread = t;
    return 0;
}

void ff_thread_join(ff_thread **thread)
{
    ff_thread *t = *thread;
    if (!t)
        return;
    if (t->thread.joinable())
        t->thread.join();
    delete t;
    *thread = NULL;
}

void ff_call_once(void (*fn)(void *), void *param)
{
    /* 标志是进程内共享的，所以这个接口只服务于一个初始化用途 */
    static std::once_flag flag;
    std::call_once(flag, fn, param);
}
