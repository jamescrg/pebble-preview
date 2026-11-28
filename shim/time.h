// Stand-in for <time.h> while compiling against pebble.h, which declares its own struct tm
// and time functions. The first nine fields of Pebble's struct tm match the host's, so the
// host C library's localtime/strftime/mktime are used as they are.
#pragma once
#include <bits/types/time_t.h>
