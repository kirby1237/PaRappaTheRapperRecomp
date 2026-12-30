/* Changed from PPSSPP's copy: decoder messages are dropped instead of going to
 * PPSSPP's logger. */
#include "compat.h"

void av_log(int, const char*, ...) {}
