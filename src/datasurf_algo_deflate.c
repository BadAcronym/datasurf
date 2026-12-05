#include "datasurf_main.h"
#include "ds_print_macros.h"

#include <inttypes.h>

#include "pd_dyn_arr.h"

#define ADLER_PRIME 65521ULL

#define BTYPE_UNCROMPRESSED   0x00
#define BTYPE_STATIC_HUFFMAN  0x01
#define BTYPE_DYNAMIC_HUFFMAN 0x02
#define BTYPE_RESERVED        0x03

#define DS_MAX_CODELEN        0x0F
#define DS_HUFF_ROOT_BITS     9
#define DS_HUFF_ROOT_SIZE     (1u << DS_HUFF_ROOT_BITS)
#define DS_TABLE_MIN_LEN      0x100000 // 1MiB

typedef struct DeflateBlock
{
    u08 BFINAL : 1;
    u08 BTYPE  : 2;
    u08 BDATA  : 5;
}
DeflateBlock;

typedef struct DynHuffBlock
{
    u08 HLIT  : 5;
    u08 HDIST : 5;
    u08 HCLEN : 4;
}
DynHuffBlock;

typedef struct HuffmanCode
{
    u16 code;
    u16 length;
    u16 symbol;
}
HuffmanCode;

typedef struct HuffmanNode
{
    i16 symbol;
    i32 children[2];
}
HuffmanNode;

typedef struct HuffmanRoot
{
    i16 symbol;
    i32 node;
    u08 bits;
}
HuffmanRoot;

typedef struct HuffmanTree
{
    HuffmanNode *nodes;
    HuffmanRoot root[DS_HUFF_ROOT_SIZE];
    u16         nodeCount;
}
HuffmanTree;

typedef struct DeflateUncompressedInfo
{
    DeflateInfo *defInfo;
    const u08   *src;
    u08         *dst;
    u64         dstLen;
    u08         *bitOffset;
    u64         *iterator;
    u32         *adlerA;
    u32         *adlerB;
}
DeflateUncompressedInfo;

// typedef struct DeflateStaticBlockInfo
// {
// }
// ;
//
// typedef struct DeflateDynamicBlockInfo
// {
// }
// ;

#define DS_END_EARLY ((u08*)1)

s_global const u08 dynHuffCodelenghOrder[19] =
{
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

s_global const u16 lengthBases[28] =
{
      3,   4,   5,   6,
      7,   8,   9,  10,
     11,  13,  15,  17,
     19,  23,  27,  31,
     35,  43,  51,  59,
     67,  83,  99, 115,
    131, 163, 195, 227,
};

s_global const u08 lengthExtraBits[28] =
{
    0, 0, 0, 0,
    0, 0, 0, 0,
    1, 1, 1, 1,
    2, 2, 2, 2,
    3, 3, 3, 3,
    4, 4, 4, 4,
    5, 5, 5, 5,
};

s_global const u16 distanceBases[30] =
{
     1,    2,    3,    4,     5,     7,
     9,    13,   17,   25,    33,    49,
     65,   97,   129,  193,   257,   385,
     513,  769,  1025, 1537,  2049,  3073,
     4097, 6145, 8193, 12289, 16385, 24577
};

s_global const u08 distanceExtraBits[30] =
{
    0,  0,  0,  0,  1,  1,
    2,  2,  3,  3,  4,  4,
    5,  5,  6,  6,  7,  7,
    8,  8,  9,  9,  10, 10,
    11, 11, 12, 12, 13, 13
};

s_global const u08 bitmasks[9] =
{
    0x00, 0x01, 0x03, 0x07, 0x0F, 0x1F, 0x3F, 0x7F, 0xFF
};

// PERF: this is still very much the bottleneck. A root table (especially of size 9)
// does not solve anything for small commits.
// Look into creating a bit reservoir, maybe that helps.
// alternatively, steer away completely from the pointer-to-bits tree data structure, if
// I can make that happen.
f_internal inline u16 readBits
(
    const u08 *src,
    u08       bitCount,
    u08       *bitOffset,
    u64       *iterator
){
    DS_ASSERT(*bitOffset < 8, "bitOffset cannot be bigger than 7.");
    DS_ASSERT(bitCount < 16, "maximum bit count to be read is 16.");

    u16 value    = 0;
    u08 bitsRead = 0;

    while(bitCount > 0)
    {
        u08 available = 8 - *bitOffset;
        u08 take      = available;

        if(DS_LIKELY(bitCount < available))
        {
            take = bitCount;
        }

        u16 part = (src[*iterator] >> *bitOffset) & bitmasks[take];

        value      |= part << bitsRead;
        bitsRead   += take;
        bitCount   -= take;
        *bitOffset += take;

        if(*bitOffset == 8)
        {
            *bitOffset = 0;
            ++(*iterator);
        }
    }

    return value;
}

f_internal inline u16 reverseBits
(
    u16 code,
    u16 length
){
    DS_ASSERT(length, "cannot reverse 0 bits.");
    DS_ASSERT(length < 16, "cannot reverse more than 15 bits.");

    code = (u16)(((code >> 1) & 0x5555U) | ((code & 0x5555U) << 1));
    code = (u16)(((code >> 2) & 0x3333U) | ((code & 0x3333U) << 2));
    code = (u16)(((code >> 4) & 0x0F0FU) | ((code & 0x0F0FU) << 4));
    code = (u16)((code >> 8) | (code << 8));

    u16 result = (u16)(code >> (16 - length));

    DS_ASSERT(result < (1u << length), "result (length %"PRIu32") %"PRIu32" >= %"
              PRIu32" (maximum)", length, result, 1u << length);

    return result;
}

f_internal void makeCanonicalCodes
(
    const u16   *lengths,
    u16         symbolCount,
    HuffmanCode *codes
){
    u16 count[DS_MAX_CODELEN + 1]    = {0};
    u16 nextCode[DS_MAX_CODELEN + 1] = {0};

    for(u16 symbol = 0; symbol < symbolCount; ++symbol)
    {
        if(lengths[symbol])
        {
            ++count[lengths[symbol]];
        }
    }

    u16 code = 0;
    for(u08 bits = 1; bits < DS_MAX_CODELEN + 1; ++bits)
    {
        code = (u16)((code + count[bits - 1]) << 1);
        nextCode[bits] = code;
    }

    i32 left = 1;
    for(u08 i = 1; i < DS_MAX_CODELEN + 1; ++i)
    {
        left = (left << 1u) - count[i];
        DS_ASSERT(left > -1, "tree is oversubscribed.")
    }

    for(u16 symbol = 0; symbol < symbolCount; ++symbol)
    {
        u16 length = lengths[symbol];

        codes[symbol].symbol = symbol;
        codes[symbol].length = length;
        codes[symbol].code   = 0;

        if(length)
        {
            u16 canonical = nextCode[length]++;

            DS_ASSERT(canonical < (1u << length), "canonical code overflow: "
                      "symbol: %"PRIu32" length: %"PRIu32" code: %"PRIu32"", symbol,
                      length, canonical);

            codes[symbol].code = reverseBits(canonical, length);
        }
    }
}

f_internal inline void insertCode
(
    HuffmanTree *tree,
    u16         code,
    u16         symbol,
    u16         length
){
    i32 node = 0;

    for(u08 i = 0; i < length; ++i)
    {
        u08 bit   = (code >> i) & 1;
        i32 child = tree->nodes[node].children[bit];

        if(child < 0)
        {
            HuffmanNode tmp;
            tmp.symbol      = -1;
            tmp.children[0] = -1;
            tmp.children[1] = -1;

            pdArrPush(tree->nodes, tmp);
            child = (i16)(pdArrSize(tree->nodes) - 1);
            tree->nodes[node].children[bit] = child;

            DS_ASSERT(child >= 0 && child < (i16)pdArrSize(tree->nodes),
                      "invalid Huffman child index: %"PRIi16", node count: %"PRIu64,
                      child, pdArrSize(tree->nodes));
        }

        node = child;
    }

    DS_ASSERT(tree->nodes[node].symbol == -1, "huffman tree is constructed incorrectly."
              "\nSymbol %"PRIu32" at node %"PRIu32" cannot be overwritten.",
              tree->nodes[node].symbol, node);

    tree->nodes[node].symbol = (i16)symbol;
}

f_internal void buildRootTable
(
    HuffmanTree *tree
){
    for(u16 prefix = 0; prefix < DS_HUFF_ROOT_SIZE; ++prefix)
    {
        HuffmanRoot *entry = &tree->root[prefix];

        entry->symbol = -1;
        entry->node   = -1;
        entry->bits   = 0;

        i32 node = 0;
        u08 bit  = 0;
        for(u08 depth = 0; depth < DS_HUFF_ROOT_BITS; ++depth)
        {
            bit  = (u08)((prefix >> depth) & 1u);
            node = tree->nodes[node].children[bit];

            if(node < 0)
            {
                break;
            }

            if(tree->nodes[node].symbol >= 0)
            {
                entry->symbol = tree->nodes[node].symbol;
                entry->bits   = depth + 1;
                break;
            }
        }

        if(entry->symbol < 0 && node >= 0)
        {
            entry->node = node;
        }
    }
}

f_internal inline void buildTree
(
    HuffmanTree *tree,
    const u16   *lengths,
    u16         symbolCount,
    bool        buildTable
){
    HuffmanNode node   = {0};
    HuffmanCode *codes = calloc(symbolCount, sizeof(HuffmanCode));

    DS_ASSERT(codes, "failed to allocate HuffmanCode array.")

    pdArrReserve(tree->nodes, symbolCount);

    // root node
    node.symbol      = -1;
    node.children[0] = -1;
    node.children[1] = -1;
    pdArrPush(tree->nodes, node);

    makeCanonicalCodes(lengths, symbolCount, codes);

    for(u16 i = 0; i < symbolCount; ++i)
    {
        if(!codes[i].length)
        {
            continue;
        }
        insertCode(tree, codes[i].code, codes[i].symbol, codes[i].length);
    }
    DS_TRACE("inserted %"PRIu32" codes into the tree.", symbolCount);

    if(buildTable)
    {
        buildRootTable(tree);
    }

    free(codes);
}

f_internal inline void destroyTree
(
    HuffmanTree *tree
){
    if(tree->nodes)
    {
        pdArrFree(tree->nodes);
    }
}

f_internal inline u16 decodeSymbol
(
    const HuffmanTree *tree,
    const u08         *src,
    u64               srcLen,
    u08               *currBitOffset,
    u64               *iterator,
    bool              useTable
){
    DS_ASSERT(*currBitOffset < 8, "currBitOffset cannot be bigger than 7.");

    i32 node  = 0;
    u08 depth = 0;

    if(useTable)
    {
        u08 avail  = 0;
        u16 prefix = 0;

        for(u08 i = 0; i < DS_HUFF_ROOT_BITS; ++i)
        {
            u64 byteDelta = ((u16)*currBitOffset + i) >> 3;

            if(*iterator >= srcLen || byteDelta >= srcLen - *iterator)
            {
                break;
            }

            u08 bitOffset = (u08)(((u16)*currBitOffset + i) & 7u);
            u08 bit = (u08)((src[*iterator + byteDelta] >> bitOffset) & 1u);

            prefix |= (u16)bit << i;
            ++avail;
        }

        const HuffmanRoot *rootEntry = &tree->root[prefix];

        // The symbol ends within the bits safely peeked.
        if(rootEntry->symbol >= 0 && rootEntry->bits <= avail)
        {
            u16 consumed = (u16)*currBitOffset + rootEntry->bits;
            *iterator += consumed >> 3;
            *currBitOffset = (u08)(consumed & 7u);

            return (u16)rootEntry->symbol;
        }

        // The first 9 bits lead to a non-terminal tree node.
        if(avail >= DS_HUFF_ROOT_BITS && rootEntry->node >= 0)
        {
            u16 consumed = (u16)*currBitOffset + DS_HUFF_ROOT_BITS;
            *iterator += consumed >> 3;
            *currBitOffset = (u08)(consumed & 7u);

            node = rootEntry->node;
            depth = DS_HUFF_ROOT_BITS;
        }
    }

    for(; depth < DS_MAX_CODELEN; ++depth)
    {
        if(*iterator >= srcLen)
        {
            DS_ASSERT(0, "truncated input while decoding Huffman symbol.");
            return U16MAX;
        }

        u08 bit = (u08)readBits(src, 1, currBitOffset, iterator);
        node = tree->nodes[node].children[bit];

        if(node < 0)
        {
            DS_ASSERT(0, "huffman code is invalid for the tree that was given.");
            return U16MAX;
        }

        if(tree->nodes[node].symbol >= 0)
        {
            return (u16)tree->nodes[node].symbol;
        }
    }

    DS_ASSERT(0, "could not find huffman code (%"PRIu32") in the tree that was given "
                 "within %"PRIu32" bits.", node, DS_MAX_CODELEN);
    return U16MAX;
}

f_internal u08 *decodeHuffmanTrees
(
    DeflateInfo *info,
    HuffmanTree *litLenTree,
    HuffmanTree *distanceTree,
    const u08   *src,
    u64         srcLen,
    u08         *dst,
    u64         dstLen,
    u08         *og,
    u08         *bitOffset,
    u64         *iterator,
    u32         *adlerA,
    u32         *adlerB,
    bool        useTable
){
    DS_TRACE("decoding max. %"PRIu64" symbols from huffman tree.", dstLen);

    for(;;)
    {
        u16 symbol = decodeSymbol(litLenTree, src, srcLen, bitOffset, iterator,
                                  useTable);

        DS_ASSERT(symbol < 286, "a symbol of 286 or higher cannot be "
                  "interpreted for the literal/length tree.");

        if(symbol < 256)
        {
            // DS_TRACE("wrote literal: 0x%X", symbol);
            *dst    = (u08)symbol;
            *adlerA = (*adlerA + *dst++)  % ADLER_PRIME;
            *adlerB = (*adlerB + *adlerA) % ADLER_PRIME;

            if(info->bytesWritten >= dstLen)
            {
                return DS_END_EARLY;
            }
            ++info->bytesWritten;

            continue;
        }
        else if(symbol == 256)
        {
            return dst;
        }

        u16 length = 0;

        if(symbol < 265)
        {
            length = symbol - 254;
        }
        else if(symbol < 285)
        {
            u16 index     = symbol - 257;
            u08 bitCount  = lengthExtraBits[index];
            u32 extraBits = 0;

            if(bitCount)
            {
                extraBits = readBits(src, bitCount, bitOffset, iterator);
            }

            length = (u16)(lengthBases[index] + extraBits);
        }
        else // symbol == 285
        {
            length = 258;
        }

        symbol = decodeSymbol(distanceTree, src, srcLen, bitOffset, iterator, useTable);

        DS_ASSERT(symbol < 30, "a symbol of 30 or higher cannot be "
                  "interpreted for the distance tree.");

        u32 distance = 0;

        if(symbol < 4)
        {
            distance = symbol + 1;
        }
        else // symbol < 30
        {
            u08 bitCount  = distanceExtraBits[symbol];
            u32 extraBits = 0;

            if(bitCount)
            {
                extraBits = readBits(src, bitCount, bitOffset, iterator);
            }

            distance = distanceBases[symbol] + extraBits;
        }

        u64 produced = (u64)(dst - og);

        if(distance > produced)
        {
            DS_ERROR("trying to go too far back: %"PRIu32" (max %"PRIu64").", distance,
                     produced);
            return 0;
        }
        else if(produced > dstLen)
        {
            DS_ERROR("output buffer overflow. wrote %"PRIu64", dstLen %"PRIu64".",
                     produced, dstLen);
            return 0;
        }
        else if(length + produced > dstLen)
        {
            DS_ERROR("output buffer overflow. length + produced %"PRIu64" too long, "
                     "max %"PRIu64".", length + produced, dstLen);
            return 0;
        }

        // DS_TRACE("LZ77: (length: %"PRIu32", distance: %"PRIu32")", length, distance);

        for(u16 l = 0; l < length; ++l)
        {
            // DS_TRACE("wrote LZ77: 0x%X <- byte #%"PRIu64", source byte #%"PRIu64"",
                     // *(dst - distance), (dst - og), (dst - og - distance));
            *dst    = *(dst - distance);
            *adlerA = (*adlerA + *dst++)  % ADLER_PRIME;
            *adlerB = (*adlerB + *adlerA) % ADLER_PRIME;

            if(info->bytesWritten >= dstLen)
            {
                return DS_END_EARLY;
            }
            ++info->bytesWritten;
        }
    }
}

f_internal u08 *readUncompressedBlock
(
    DeflateUncompressedInfo *info
){
    DS_TRACE("reading uncompressed block at byte %"PRIu64", bit offset %"PRIu8".",
             *info->iterator, *info->bitOffset);

    if(*info->bitOffset)
    {
        readBits(info->src, (8 - *info->bitOffset), info->bitOffset, info->iterator);
    }

    u16 LEN = readBits(info->src, 8, info->bitOffset, info->iterator);
    LEN += (readBits(info->src, 8, info->bitOffset, info->iterator) << 8);
    u16 NLEN = readBits(info->src, 8, info->bitOffset, info->iterator);
    NLEN += (readBits(info->src, 8, info->bitOffset, info->iterator) << 8);

    u16 COMP = LEN ^ 0xFFFF;

    DS_TRACE("identified LEN: %"PRIu32" bytes", LEN);

    if(!LEN)
    {
        DS_TRACE("skipping 0-length block.");
        return info->dst;
    }

    if(NLEN != COMP)
    {
        DS_ERROR("NLEN does not match 1's complement of LEN: LEN: %"PRIu32", "
                 "NLEN: %"PRIu32", COMP: %"PRIu32"", LEN, NLEN, COMP);
        return 0;
    }

    for(u32 j = 0; j < LEN; ++j)
    {
        *info->dst    = info->src[*info->iterator];
        *info->adlerA = (*info->adlerA + *info->dst++)  % ADLER_PRIME;
        *info->adlerB = (*info->adlerB + *info->adlerA) % ADLER_PRIME;
        *info->iterator += 1;

        if(info->defInfo->bytesWritten >= info->dstLen)
        {
            return DS_END_EARLY;
        }
        ++info->defInfo->bytesWritten;
    }

    return info->dst;
}

f_internal u08 *readStaticBlock
(
    DeflateInfo *info,
    const u08   *src,
    u64         srcLen,
    u08         *dst,
    u64         dstLen,
    u08         *og,
    u08         *bitOffset,
    u64         *iterator,
    u32         *adlerA,
    u32         *adlerB,
    bool        useTable
){
    DS_TRACE("reading static block at byte %"PRIu64", bit offset %"PRIu8".",
             *iterator, *bitOffset);

    // FIXME: this is not thread safe.
    // v_persistent bool staticTreesInit = true;
    // v_persistent HuffmanTree staticLitLenTree          = {0};
    // v_persistent HuffmanTree staticDistanceTree        = {0};
    // v_persistent u16         staticLitLenLengths[288]  = {0};
    // v_persistent u16         staticDistanceLengths[32] = {0};
    //
    // if(staticTreesInit)
    // {
    //     staticTreesInit = false;
    //
    //     for(u16 i = 0; i < 144; ++i)
    //     {
    //         staticLitLenLengths[i] = 8;
    //     }
    //     for(u16 i = 144; i < 256; ++i)
    //     {
    //         staticLitLenLengths[i] = 9;
    //     }
    //     for(u16 i = 256; i < 280; ++i)
    //     {
    //         staticLitLenLengths[i] = 7;
    //     }
    //     for(u16 i = 280; i < 288; ++i)
    //     {
    //         staticLitLenLengths[i] = 8;
    //     }
    //     for(u16 i = 0; i < 32; ++i)
    //     {
    //         staticDistanceLengths[i] = 5;
    //     }
    //
    //     buildTree(&staticLitLenTree,   staticLitLenLengths,   288, useTable);
    //     buildTree(&staticDistanceTree, staticDistanceLengths, 32,  useTable);
    // }
    //
    // dst = decodeHuffmanTrees(info, &staticLitLenTree, &staticDistanceTree, src, srcLen,
    //                          dst, dstLen, og, bitOffset, iterator, adlerA, adlerB,
    //                          useTable);

    u16 litLenLengths[288] = {0};

    for(u16 i = 0; i < 144; ++i)
    {
        litLenLengths[i] = 8;
    }
    for(u16 i = 144; i < 256; ++i)
    {
        litLenLengths[i] = 9;
    }
    for(u16 i = 256; i < 280; ++i)
    {
        litLenLengths[i] = 7;
    }
    for(u16 i = 280; i < 288; ++i)
    {
        litLenLengths[i] = 8;
    }
    u16 distLengths[32] = {0};
    for(u16 i = 0; i < 32; ++i)
    {
        distLengths[i] = 5;
    }

    HuffmanTree literalLengthTree = {0};
    HuffmanTree distanceTree      = {0};

    buildTree(&literalLengthTree, litLenLengths, 288, useTable);
    buildTree(&distanceTree, distLengths, 32, useTable);

    dst = decodeHuffmanTrees(info, &literalLengthTree, &distanceTree, src, srcLen, dst,
                             dstLen, og, bitOffset, iterator, adlerA, adlerB, useTable);

    destroyTree(&literalLengthTree);
    destroyTree(&distanceTree);

    return dst;
}

f_internal u08 *readDynamicBlock
(
    DeflateInfo *info,
    const u08   *src,
    u64         srcLen,
    u08         *dst,
    u64         dstLen,
    u08         *og,
    u08         *bitOffset,
    u64         *iterator,
    u32         *adlerA,
    u32         *adlerB,
    bool        useTable
){
    DS_TRACE("reading dynamic block at byte %"PRIu64", bit offset %"PRIu8".",
             *iterator, *bitOffset);

    DynHuffBlock dBlock = {0};

    dBlock.HLIT  = (u08)readBits(src, 5, bitOffset, iterator);
    dBlock.HDIST = (u08)readBits(src, 5, bitOffset, iterator);
    dBlock.HCLEN = (u08)readBits(src, 4, bitOffset, iterator);

    DS_TRACE("HLIT:  %2"PRIu16", actual: %3"PRIu16, dBlock.HLIT,  dBlock.HLIT  + 257);
    DS_TRACE("HDIST: %2"PRIu16", actual: %3"PRIu16, dBlock.HDIST, dBlock.HDIST + 1);
    DS_TRACE("HCLEN: %2"PRIu16", actual: %3"PRIu16, dBlock.HCLEN, dBlock.HCLEN + 4);
    DS_TRACE("read header at byte %"PRIu64", bit offset %"PRIu8".",
             *iterator, *bitOffset);

    u16 compressLengths[19] = {0};

    // read HCLEN + 4 number of codelengths, each being 3 bits.
    for(u08 j = 0; j < dBlock.HCLEN + 4; ++j)
    {
        u08 symbol = dynHuffCodelenghOrder[j];
        compressLengths[symbol] = (u08)readBits(src, 3, bitOffset, iterator);
    }

    u16 litLenTreeLength = dBlock.HLIT  + 257;
    u08 distTreeLength   = dBlock.HDIST + 1;
    u16 totalLength      = litLenTreeLength + distTreeLength;
    u16 litDistLengths[totalLength];
    u16 previousLength = 0;

    // I now need to model and construct the "canonical" huffman tree
    // using the lengths in compressLengths, before I can obtain the
    // codes for the other two trees.
    HuffmanTree encodedTree = {0};
    buildTree(&encodedTree, compressLengths, 19, useTable);

    for(u16 j = 0; j < totalLength; ++j)
    {
        u16 symbol = decodeSymbol(&encodedTree, src, srcLen, bitOffset, iterator,
                                  useTable);

        DS_ASSERT(symbol < 19, "A symbol above 18 (%"PRIu32") from the compressed tree"
                  " cannot be interpreted.", symbol);

        if(symbol < 16)
        {
            // literal length
            litDistLengths[j] = (u08)symbol;
            previousLength    = (u08)symbol;
        }
        else if(symbol == 16)
        {
            // repeat previous length, 3-6 times
            u08 repeat = 3 + (u08)readBits(src, 2, bitOffset, iterator);
            for(u08 k = 0; k < repeat; ++k)
            {
                DS_ASSERT(j + k < totalLength, "index into litDistLengths %"PRIu32
                          " exceeds maximum of %"PRIu32".", j, totalLength)
                litDistLengths[j + k] = previousLength;
            }
            j += repeat - 1;
        }
        else if(symbol == 17)
        {
            // repeat zero, 3-10 times
            u08 repeat = 3 + (u08)readBits(src, 3, bitOffset, iterator);
            for(u08 k = 0; k < repeat; ++k)
            {
                DS_ASSERT(j + k < totalLength, "index into litDistLengths %"PRIu32
                          " exceeds maximum of %"PRIu32".", j, totalLength)
                litDistLengths[j + k] = 0;
            }
            j += repeat - 1;
            previousLength = 0;
        }
        else if(symbol == 18)
        {
            // repeat zero, 11-138 times.
            u08 repeat = 11 + (u08)readBits(src, 7, bitOffset, iterator);
            for(u08 k = 0; k < repeat; ++k)
            {
                DS_ASSERT(j + k < totalLength, "index into litDistLengths %"PRIu32
                          " exceeds maximum of %"PRIu32".", j, totalLength)
                litDistLengths[j + k] = 0;
            }
            j += repeat - 1;
            previousLength = 0;
        }
    }

    HuffmanTree literalLengthTree = {0};
    HuffmanTree distanceTree      = {0};
    buildTree(&literalLengthTree, litDistLengths, litLenTreeLength, useTable);
    buildTree(&distanceTree, &litDistLengths[litLenTreeLength],
              distTreeLength, useTable);

    // with the two trees constructed, we can go through them and finally decode
    // the data! since it's actually interleaved, like this:
    // ...
    // literal
    // length + distance
    // literal
    // ...

    dst = decodeHuffmanTrees(info, &literalLengthTree, &distanceTree, src, srcLen, dst,
                             dstLen, og, bitOffset, iterator, adlerA, adlerB, useTable);

    destroyTree(&literalLengthTree);
    destroyTree(&distanceTree);
    destroyTree(&encodedTree);

    return dst;
}

DeflateInfo dsReadDeflate
(
    const u08 *src,
    u64       srcLen,
    u08       *dst,
    u64       dstLen
){
    u08 *og = dst;

    bool useTable = srcLen > DS_TABLE_MIN_LEN;

    u08 bitOffset = 0;
    u32 adlerA    = 1;
    u32 adlerB    = 0;

    u64 i = 0;
    bool endStream = false;

    DeflateInfo  resultInfo = {0};
    DeflateBlock block      = {0};

    DeflateUncompressedInfo uncompressedInfo = {0};
    uncompressedInfo.defInfo  = &resultInfo;
    uncompressedInfo.src      = src;
    uncompressedInfo.dstLen   = dstLen;
    uncompressedInfo.adlerA   = &adlerA;
    uncompressedInfo.adlerB   = &adlerB;
    uncompressedInfo.iterator = &i;

    // TODO: store the static tree in here somehow?
    // DeflateStaticBlockInfo  staticInfo       = {0};
    // DeflateDynamicBlockInfo dynamicInfo      = {0};

    while(!endStream)
    {
        DS_TRACE("starting new block at byte %"PRIu64", bit offset %"PRIu8".",
                 i, bitOffset);
        block.BFINAL = (u08)readBits(src, 1, &bitOffset, &i);
        if(block.BFINAL)
        {
            DS_TRACE("BFINAL found.");
            resultInfo.doneReading = true;
            endStream = true;
        }

        block.BTYPE = (u08)readBits(src, 2, &bitOffset, &i);
        DS_TRACE("BTYPE: %"PRIu8"", block.BTYPE);

        if(block.BTYPE == BTYPE_UNCROMPRESSED)
        {
            uncompressedInfo.dst       = dst;
            uncompressedInfo.bitOffset = &bitOffset;
            dst = readUncompressedBlock(&uncompressedInfo);
            if(dst == DS_END_EARLY)
            {
                resultInfo.doneReading = false;
                endStream = true;
                break;
            }
            else if(!dst)
            {
                DS_ERROR("failed to read uncompressed huffman block.");
                goto error;
            }
        }
        else if(block.BTYPE == BTYPE_STATIC_HUFFMAN)
        {
            dst = readStaticBlock(&resultInfo, src, srcLen, dst, dstLen, og, &bitOffset,
                                  &i, &adlerA, &adlerB, useTable);
            if(dst == DS_END_EARLY)
            {
                resultInfo.doneReading = false;
                endStream = true;
                break;
            }
            else if(!dst)
            {
                DS_ERROR("failed to read static huffman block.");
                goto error;
            }
        }
        else if(block.BTYPE == BTYPE_DYNAMIC_HUFFMAN)
        {
            dst = readDynamicBlock(&resultInfo, src, srcLen, dst, dstLen, og,
                                   &bitOffset, &i, &adlerA, &adlerB, useTable);
            if(dst == DS_END_EARLY)
            {
                resultInfo.doneReading = false;
                endStream = true;
                break;
            }
            else if(!dst)
            {
                DS_ERROR("failed to read dynamic huffman block.");
                goto error;
            }
        }
        else // block.BTYPE == BTYPE_RESERVED
        {
            DS_ERROR("BTYPE of 3 is reserved.");
            goto error;
        }
        DS_TRACE("ending deflate block at byte index %"PRIu64", bit offset %"PRIu8".",
                 i, bitOffset);
    }

    if(bitOffset)
    {
        bitOffset = 0;
        ++i;
    }

    DS_TRACE("ending deflate stream at byte index %"PRIu64", bit offset %"PRIu8".", i,
             bitOffset);

    resultInfo.checksum  = (adlerB << 16) | adlerA;
    resultInfo.success   = true;
    resultInfo.bytesRead = i;
    return resultInfo;

error:
    return resultInfo;
}
