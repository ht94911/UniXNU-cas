#pragma once
/* Retain the qualified runtime lock fixture; capture only the worker's errno. */
#define IOLog retained_runtime_IOLog_not_called
#include "../../runtime/IOKit/IOLib.h"
#undef IOLog
void IOLog(const char *, ...);
