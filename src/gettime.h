#ifndef _BS_GETTIME_H_
#define _BS_GETTIME_H_

#include <stdint.h>

uint64_t nowNanos(void);
// Wall-clock epoch time in nanoseconds (UTC). Unlike nowNanos(), this is the
// clock backing the GameMaker date/os-time builtins.
uint64_t nowRealtimeNanos(void);

#endif /* _BS_GETTIME_H_ */
