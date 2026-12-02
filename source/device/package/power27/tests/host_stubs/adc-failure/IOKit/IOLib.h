#pragma once
// Keep the existing lock fixture; capture only this new case's real IOLog.
#define IOLog np_adc_failure_unused_log
#include "../../runtime/IOKit/IOLib.h"
#undef IOLog
void IOLog(const char *,...) __attribute__((format(printf,1,2)));
