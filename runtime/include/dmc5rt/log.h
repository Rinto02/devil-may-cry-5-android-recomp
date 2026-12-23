#pragma once
namespace dmc5rt { void log_line(const char* tag, const char* msg); }
#define DMC5RT_LOG(tag, msg) ::dmc5rt::log_line(tag, msg)
