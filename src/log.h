// src/log.h
#pragma once

#include <windows.h>

namespace lelive {

void log_init(bool enabled);
void log_close();
void log_msg(const wchar_t* fmt, ...);

} // namespace lelive
