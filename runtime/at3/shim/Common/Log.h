/* Stand-in for PPSSPP's Common/Log.h: the decoder's messages go to native_log.txt */
#pragma once
extern "C" void rt_log(const char *fmt, ...);
namespace Log { enum { ME }; }
#define ERROR_LOG(cat, ...) rt_log(__VA_ARGS__)
#define WARN_LOG(cat, ...)  rt_log(__VA_ARGS__)
#define INFO_LOG(cat, ...)  do { } while (0)
#define DEBUG_LOG(cat, ...) do { } while (0)
