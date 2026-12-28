/*
 * FFplay 封装入口。
 *
 * fftools/ffplay.c 是从 FFmpeg 源码拷入的原始播放器实现，这里只把它的
 * main() 改名为 ffplay_main() 并通过本头文件导出，供上层（Qt 等）调用。
 */

#ifndef FFTOOLS_FFPLAY_H
#define FFTOOLS_FFPLAY_H

#ifdef __cplusplus
extern "C" {
#endif

/* 用法与 ffplay 命令行一致：argv[0] 为程序名，其后为 ffplay 的选项和输入文件 */
int ffplay_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* FFTOOLS_FFPLAY_H */
