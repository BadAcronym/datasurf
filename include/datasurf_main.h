#ifndef DATASURF_H
#define DATASURF_H

#define f_internal   static
#define s_global     static
#define v_persistent static
#define BILLION    1000000000L

#define DS_LIKELY(c)   __builtin_expect(!!(c), 1)
#define DS_UNLIKELY(c) __builtin_expect(!!(c), 0)

#include "pd_int_types.h"

// contains both the compressed amount of bytes read,
// as well as the decompressed amount of bytes produced.
// we might succeed in reading less than the total amount
// of bytes that could be decoded, hence success != done.
typedef struct DeflateInfo
{
    u64  cursor;
    u64  bytesRead;
    u64  bytesWritten;
    bool doneReading;
    bool success;
}
DeflateInfo;

// `cap` is the actual cap on your output buffer size.
// returns both the compressed amount of bytes read,
// as well as the decompressed amount of bytes produced.
// if `cap` bytes are filled, but there is still more data
// to read, `doneReading` will be false.
extern DeflateInfo dsReadZlibPtr
(
    const u08 *src,
    u64       srcLen,
    u08       *dst,
    u64       cap
);

extern DeflateInfo dsReadDeflate
(
    const u08 *src,
    u64       srcLen,
    u08       *dst,
    u64       dstLen,
    u32       *checksum
);

extern u64 dsQueryMonotonic
(
    void
);

#endif
