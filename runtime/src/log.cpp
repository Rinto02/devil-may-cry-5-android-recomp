#include "dmc5rt/log.h"
#include <cstdio>
#ifdef __ANDROID__
#include <android/log.h>
#endif
namespace dmc5rt {
void log_line(const char* tag, const char* msg) {
#ifdef __ANDROID__
  __android_log_print(ANDROID_LOG_INFO, tag, "%s", msg);
#else
  std::fprintf(stderr, "[%s] %s\n", tag, msg);
#endif
}
}  // namespace dmc5rt
