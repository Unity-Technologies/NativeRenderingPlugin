#pragma once

#include "RenderingPluginInterface.h"

void SetPluginLogCallback(Insta360LogCallback callback);
void LogMessage(Insta360LogLevel level, const char* fmt, ...);
