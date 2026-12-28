#include "SpdLogInit.hpp"


#include "spdlog/sinks/rotating_file_sink.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/sinks/dist_sink.h"
#include <iostream>
#include <chrono>
#include <string>
#include <thread>
#include <iomanip>
#include <sstream>
#include <ctime>
#include <filesystem>

// 定义全局logger指针
std::shared_ptr<spdlog::logger> g_logger;
std::shared_ptr<spdlog::logger> g_av_logger;

namespace {

//日志策略: 按天建文件夹(yyyy_MM_dd), 当天文件夹内最多10个文件每个最大1M(新的替换旧的),
//超出一个月(30天)的日期文件夹启动时/跨天时自动删除
constexpr int kKeepDays = 30;               //日期文件夹保留天数
constexpr std::size_t kMaxFileSize = 1024 * 1024; //单文件最大 1M
constexpr std::size_t kMaxFiles = 10;             //当天文件夹内最多文件数

//日志格式(初始化与跨天换sink时都要设置, dist_sink的add_sink不会向新sink传播格式)
const char* kLogPattern = "[%Y-%m-%d %H:%M:%S.%e] [%l] [%s:%#] %v";

std::tm local_time() {
    std::time_t now = std::time(nullptr);
    std::tm tm = {};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    return tm;
}

//当天日期文件夹名 yyyy_MM_dd
std::string today_folder_name() {
    std::tm tm = local_time();
    char buf[16] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y_%m_%d", &tm);
    return buf;
}

//创建指定日期文件夹内的旋转文件sink(单文件1M, 最多10个, 新的替换旧的)
spdlog::sink_ptr make_day_file_sink(const std::filesystem::path& rootFolder,
                                    const std::string& fileName,
                                    const std::string& day) {
    const std::filesystem::path dayFolder = rootFolder / day;
    std::filesystem::create_directories(dayFolder);

    auto sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
        (dayFolder / fileName).string(), kMaxFileSize, kMaxFiles);
    sink->set_level(spdlog::level::debug); //文件日志保持debug级别
    sink->set_pattern(kLogPattern);
    return sink;
}

//删除根目录下超过一个月的日期文件夹(名字形如 yyyy_MM_dd 的才动)
void cleanup_old_log_folders(const std::filesystem::path& rootFolder) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(rootFolder, ec)) {
        return;
    }

    //截止时间: 当前时间往前推30天
    const auto cutoff = std::chrono::system_clock::now() - std::chrono::hours(24 * kKeepDays);

    for (fs::directory_iterator it(rootFolder, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) {
            continue;
        }

        //解析文件夹名 yyyy_MM_dd 为时间点, 非该命名的文件夹不动
        const std::string name = it->path().filename().string();
        std::tm tm = {};
        std::istringstream ss(name);
        ss >> std::get_time(&tm, "%Y_%m_%d");
        if (ss.fail()) {
            continue;
        }
        tm.tm_hour = 0; tm.tm_min = 0; tm.tm_sec = 0;
        const std::time_t folderTime = std::mktime(&tm);
        if (folderTime == -1) {
            continue;
        }

        if (std::chrono::system_clock::from_time_t(folderTime) < cutoff) {
            std::error_code delEc;
            fs::remove_all(it->path(), delEc);
            if (!delEc) {
                std::cout << "cleanup old log folder: " << name << std::endl;
            }
        }
    }
}

/*
 * 按统一的日志策略创建一个日志记录器，只负责控制台和文件，不注册到 spdlog：
 * 按天建文件夹（yyyy_MM_dd）、单文件 1M、当天最多 10 个文件、保留 30 天、跨天自动换文件夹。
 * 业务日志和播放器（FFmpeg）日志都通过它创建，只是文件夹、文件名和记录器名字不同。
 * withConsole 为 true 时同时输出到控制台。
 */
std::shared_ptr<spdlog::logger> make_daily_logger(const char* loggerName,
                                                  const std::string& folderName,
                                                  const std::string& fileName,
                                                  bool withConsole) {
    //根目录: folderName (如 DeviceLog)
    const std::filesystem::path rootFolder(folderName);

    //1. 启动时先清理超过一个月的日期文件夹
    cleanup_old_log_folders(rootFolder);

    //2. 当天日期文件夹: folderName/yyyy_MM_dd/
    //分发sink挂在logger下: 程序跨天运行时在dist内原子换当天文件sink(add/remove带锁线程安全)
    auto dist_sink = std::make_shared<spdlog::sinks::dist_sink_mt>();

    if (withConsole) {
        //控制台输出目标(彩色输出)
        auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        console_sink->set_level(spdlog::level::info); //可单独设置控制台日志级别
        dist_sink->add_sink(console_sink);
    }

    //当天旋转文件目标(单文件1M, 最多10个, 新的替换旧的)
    spdlog::sink_ptr file_sink = make_day_file_sink(rootFolder, fileName, today_folder_name());
    dist_sink->add_sink(file_sink);

    auto logger = std::make_shared<spdlog::logger>(loggerName, dist_sink);

    //设置日志格式(适用于所有sink)
    logger->set_pattern(kLogPattern);

    //设置日志级别(可被单个sink的级别覆盖)
    logger->set_level(spdlog::level::debug);

    //3. 跨天守护线程: 程序常年不重启, 检测到日期变化后切换到新日期文件夹的文件sink,
    //   并清理超期文件夹; 换sink失败(如磁盘满)保留旧sink继续写, 下轮再试
    std::thread([dist_sink, rootFolder, fileName, file_sink]() mutable {
        std::string curDay = today_folder_name();
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(60));

            const std::string newDay = today_folder_name();
            if (newDay == curDay) {
                continue; //未跨天
            }

            try {
                auto new_sink = make_day_file_sink(rootFolder, fileName, newDay);

                dist_sink->remove_sink(file_sink); //移除旧文件sink(引用归零关闭旧文件句柄)
                dist_sink->add_sink(new_sink);
                file_sink = new_sink;
                curDay = newDay;

                cleanup_old_log_folders(rootFolder);
            }
            catch (...) {
                //保留旧sink继续写, 下一轮再尝试切换
            }
        }
    }).detach();

    return logger;
}

} // namespace

void init_logger(std::string folderName,std::string fileName)
{
  try {
    //创建复合日志记录器(同时输出到控制台和文件)
    g_logger = make_daily_logger("global_logger", folderName, fileName, true);

    //注册为默认日志器(重复初始化时先卸载旧注册)
    spdlog::drop("global_logger");
    spdlog::register_logger(g_logger);
    spdlog::set_default_logger(g_logger);

    //刷新策略 - 每5秒刷新一次日志到磁盘
    spdlog::flush_every(std::chrono::seconds(5));

    //注册异常处理
    spdlog::set_error_handler([](const std::string& msg) {
        std::cerr << "SPDLOG ERROR: " << msg << std::endl;
    });

    SPDLOG_INFO("SPDLOG_INFO 日志初始化成功 - 按天文件夹/单文件1M/当天最多10个/保留一个月");

  } catch (const spdlog::spdlog_ex& ex) {
    std::cerr << "Log initialization failed: " << ex.what() << std::endl;
    throw;
  } catch (const std::exception& ex) {
    std::cerr << "Error: " << ex.what() << std::endl;
    throw;
  }
}

void init_av_logger(std::string folderName,std::string fileName)
{
  try {
    //播放器日志只写文件，不输出到控制台，这样控制台里只有业务日志
    g_av_logger = make_daily_logger("av_logger", folderName, fileName, false);
    // FFmpeg 的日志没有源码位置，去掉格式里的文件名和行号；警告和错误立即写盘，其余按周期刷新
    g_av_logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    g_av_logger->flush_on(spdlog::level::warn);
    spdlog::drop("av_logger");
    spdlog::register_logger(g_av_logger);

    g_av_logger->info("播放器日志初始化成功 - 按天文件夹/单文件1M/当天最多10个/保留一个月");

  } catch (const spdlog::spdlog_ex& ex) {
    std::cerr << "AV log initialization failed: " << ex.what() << std::endl;
    throw;
  } catch (const std::exception& ex) {
    std::cerr << "Error: " << ex.what() << std::endl;
    throw;
  }
}

std::shared_ptr<spdlog::logger> get_av_logger() {
  if (!g_av_logger) {
    throw std::runtime_error("AV logger not initialized. Call init_av_logger() first.");
  }
  return g_av_logger;
}

std::shared_ptr<spdlog::logger> get_logger() {
  if (!g_logger) {
    throw std::runtime_error("Logger not initialized. Call init_logger() first.");
  }
  return g_logger;
}
