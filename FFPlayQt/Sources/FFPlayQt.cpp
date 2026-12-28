// FFPlayQt.cpp: 定义应用程序的入口点。
//

#include "FFPlayQt.h"

#include <qwidget.h>
#include <QIcon>
#include <qapplication.h>

#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
#include "Windows.h"
#endif // Q_WIN_32

#include "SpdLogInit/SpdLogInit.hpp"
#include "MainWidget/FFPlayQtWidget.h"
#include "Player/VideoPlayer.h"

#include <QTimer>
#include <atomic>
#include <string>
#include <thread>

#ifdef Q_OS_WIN
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "psapi.lib")
#include <dbghelp.h>
#include <psapi.h>

namespace {

constexpr ULONGLONG kHangTimeoutMs = 5000;   // 界面线程超过这么久没有响应，就认为是卡死
constexpr int kMaxDumpPerHang = 2;           // 一次卡死最多记录几次调用栈

// 界面线程最近一次“报平安”的时刻。界面线程卡住后心跳定时器不再触发，这个值就不再更新
std::atomic<ULONGLONG> g_uiHeartbeat{ GetTickCount64() };
// 界面线程句柄的副本，看门狗线程用它读取界面线程的调用栈
HANDLE g_uiThread = nullptr;

// 把地址写成“模块名+偏移”的形式
void describeAddress(DWORD64 address, std::string &out)
{
    HMODULE module = nullptr;
    char name[MAX_PATH] = { 0 };

    out.clear();
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &module) &&
        GetModuleBaseNameA(GetCurrentProcess(), module, name, MAX_PATH))
    {
        out = name;
    }
    else
    {
        module = nullptr;
        out = "?";
    }
    char offset[32] = { 0 };
    snprintf(offset, sizeof(offset), "+0x%llx", static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(module)));
    out += offset;
}

// 读取界面线程当前的调用栈，整理成文字。调用时界面线程必须处于暂停状态
std::string captureUiThreadStack()
{
    CONTEXT context = {};
    context.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(g_uiThread, &context))
        return "无法读取界面线程的寄存器";

    STACKFRAME64 frame = {};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;

    // 符号信息只在看门狗线程里使用（dbghelp 的函数不是线程安全的）
    HANDLE process = GetCurrentProcess();
    std::string text;
    for (int i = 0; i < 40 && frame.AddrPC.Offset != 0; ++i)
    {
        char buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME] = { 0 };
        SYMBOL_INFO *symbol = reinterpret_cast<SYMBOL_INFO *>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = MAX_SYM_NAME;

        DWORD64 displacement = 0;
        std::string where;
        if (SymFromAddr(process, frame.AddrPC.Offset, &displacement, symbol))
        {
            where = symbol->Name;
            char tail[32] = { 0 };
            snprintf(tail, sizeof(tail), "+0x%llx", static_cast<unsigned long long>(displacement));
            where += tail;
        }
        std::string location;
        describeAddress(frame.AddrPC.Offset, location);

        IMAGEHLP_LINE64 line = {};
        line.SizeOfStruct = sizeof(line);
        DWORD lineOffset = 0;
        if (SymGetLineFromAddr64(process, frame.AddrPC.Offset, &lineOffset, &line))
            location += std::string(" (") + line.FileName + ":" + std::to_string(line.LineNumber) + ")";

        char index[16] = { 0 };
        snprintf(index, sizeof(index), "#%d  ", i);
        text += index;
        text += where.empty() ? location : where + "  [" + location + "]";
        text += "\n";

        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, g_uiThread, &frame, &context, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
            break;
    }
    return text;
}

void hangWatchdogMain()
{
    int dumps = 0;
    ULONGLONG lastDump = 0;

    for (;;)
    {
        Sleep(500);
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG idle = now - g_uiHeartbeat.load();

        if (idle < kHangTimeoutMs)
        {
            dumps = 0;
            continue;
        }
        // 一次卡死只记录前几次调用栈，每次之间留出间隔，避免刷满日志
        if (dumps >= kMaxDumpPerHang || now - lastDump < 3000)
            continue;

        // 暂停界面线程再读调用栈，保证读到的寄存器和栈是一致的
        std::string stack;
        if (SuspendThread(g_uiThread) != static_cast<DWORD>(-1))
        {
            stack = captureUiThreadStack();
            ResumeThread(g_uiThread);
        }
        get_logger()->error("界面线程已经 {} 毫秒没有响应，当前调用栈（第 0 行是它此刻停住的位置）：\n{}",
                            static_cast<unsigned long long>(idle), stack);
        lastDump = now;
        ++dumps;
    }
}

// 启动卡死检测：界面线程定时更新心跳，后台线程发现心跳停止就把界面线程的调用栈写入业务日志
void startHangWatchdog()
{
    HANDLE current = GetCurrentThread();
    DuplicateHandle(GetCurrentProcess(), current, GetCurrentProcess(), &g_uiThread, 0, FALSE, DUPLICATE_SAME_ACCESS);

    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);

    std::thread(hangWatchdogMain).detach();
}

} // namespace
#endif

int main(int argc, char **argv)
{
#ifdef _WIN32
    // Windows 控制台使用 UTF-8，避免中文日志乱码
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

#ifdef _WIN32
    // 2. 核心代码：告诉 Windows，当发生找不到 DLL 或 找不到函数入口等严重错误时，
    // 不要弹窗！直接静默把错误码返回给程序内部处理。
    UINT oldMode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    SetErrorMode(oldMode | SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
#endif

#ifdef __linux
    QCoreApplication::setAttribute(Qt::AA_UseSoftwareOpenGL);
#endif
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);

    QGuiApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QGuiApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);

    QApplication a(argc, argv);
    a.setWindowIcon(QIcon(":/icons/app.png"));

    init_logger("Log","qtpLayer.txt");
    // 播放器（FFmpeg）的日志与业务日志分开存放
    init_av_logger("AVLog","avlog.txt");
    VideoPlayer::installLogHandler();

#ifdef Q_OS_WIN
    // 界面线程卡死时，自动把界面线程的调用栈写入业务日志
    QTimer heartbeat;
    heartbeat.setInterval(200);
    QObject::connect(&heartbeat, &QTimer::timeout, [] { g_uiHeartbeat.store(GetTickCount64()); });
    heartbeat.start();
    startHangWatchdog();
#endif

    FFPlayQtWidget w;
    // 启动时若带上了视频文件路径，直接播放该文件
    if (argc > 1)
        w.openFile(QString::fromLocal8Bit(argv[1]));
    w.show();

    
    return a.exec();
}
