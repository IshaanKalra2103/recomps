#pragma once

#include <stdio.h>

void log_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
extern int g_log_level;  // 0 = errors, 1 = info, 2 = trace HLE calls

#define LOG(...) log_printf(__VA_ARGS__)
#define TRACE(...) do { if (g_log_level >= 2) log_printf(__VA_ARGS__); } while (0)
