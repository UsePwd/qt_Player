#pragma once
#include <memory>
#include "spdlog/spdlog.h"

#include <sstream>
#include <vector>


// 声明全局logger指针（extern表示定义在其他文件）
extern std::shared_ptr<spdlog::logger> g_logger;
// 播放器（FFmpeg）日志的logger，与业务日志分开存放
extern std::shared_ptr<spdlog::logger> g_av_logger;

// 函数声明（非定义）
void init_logger(std::string folderName,std::string fileName);
std::shared_ptr<spdlog::logger> get_logger();

// 播放器日志：文件生成规则与业务日志相同，只写文件、不输出到控制台
void init_av_logger(std::string folderName,std::string fileName);
std::shared_ptr<spdlog::logger> get_av_logger();

template<typename T>
std::ostream& operator<<(std::ostream& os,const std::vector<T>& vec) {
  for (const auto& num : vec) {
    os << num;
  }
  return os;
}