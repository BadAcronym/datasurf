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
    u32  checksum;
}
DeflateInfo;

// `dstLen` is the actual size of your output buffer.
// returns both the compressed amount of bytes read,
// as well as the decompressed amount of bytes produced.
// if `dstLen` bytes are filled, but there is still more data
// to read, `doneReading` will be false.
// `validate` dictates whether the checksum will be calculated and checked.
DeflateInfo dsReadZlibPtr
(
    const u08 *src,
    u64       srcLen,
    u08       *dst,
    u64       dstLen,
    bool      validate
);

extern DeflateInfo dsReadDeflate
(
    const u08 *src,
    u64       srcLen,
    u08       *dst,
    u64       dstLen,
    bool      validate
);

extern u64 dsQueryMonotonic
(
    void
);

#endif
