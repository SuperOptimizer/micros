/* The disk format of micros's file system, version 1. A volume (a partition, or a whole disk) is blocks of 4096 bytes,
   numbered from 0; everything is little-endian. tools/mfs.py is the other implementation of it.

   Blocks 0 and 1 each hold a Super, the same twice; if they differ, the valid one with the higher `gen` counts. It names a log, and the log is all there
   is besides the files' data: read from its start, its records make every directory, name and file, and say where the
   data is. What no record of it covers is free. A change is a few records at the log's end. When the log has grown
   long a new one is written elsewhere that says the same in fewer words, and then both Supers, which name it: first the
   one that did not count, or either if they were the same, and once that is on the disk the other.

   The log is a chain of runs of blocks, written in chunks: a Chunk, then `len` bytes of records, up to whole blocks. The
   next chunk is in the next block, or where `next` says. A chunk belongs to the log if its id is the log's, its seq
   one more than the chunk's before it (from 0), its prev that chunk's crc (from 0) and its own crc is right; the first
   one that is not is the end. Chunks marked MFS_MORE and the first after them that is not are one change: they count
   together or, if the end comes before the last, not at all. A record may be cut in two between them. No change is
   written before the one before it is on the disk. So where the power went there can be parts of one change after the end; a
   whole one with another after it (whose prev says so) means that the log has been damaged, and the volume is not to be written to.

   crc: CRC-32 as in zip files, of the whole structure (a Chunk with its records) with crc itself taken as 0. */
#ifndef MICROS_MFS_H
#define MICROS_MFS_H
#include <stdint.h>

#define MFS_BLOCK   4096u
#define MFS_MAGIC   0x316c6f7673666dull /* "mfsvol1" */
#define MFS_VERSION 1
#define MFS_CHUNK   0x474f4c4du /* "MLOG" */
#define MFS_MORE    1u
#define MFS_CHUNK_BLOCKS 256u /* a chunk is at most so long */

typedef struct {
    uint64_t magic;
    uint32_t version, crc; /* of the whole block */
    uint64_t gen, nblocks;
    uint64_t log_id, log_start, log_blocks; /* its first run */
    uint8_t uuid[16];
    char label[32]; /* NUL-terminated: micros puts the volume at /LABEL */
    uint8_t rest[MFS_BLOCK - 104];
} MfsSuper;
typedef struct {
    uint32_t magic, crc;
    uint64_t id, seq;
    uint32_t len, flags, prev, rsv;
    uint64_t next, next_blocks; /* the run the log goes on in, if this chunk fills the one it is in; else 0 */
    uint64_t rsv2;
} MfsChunk;
static_assert(sizeof(MfsSuper) == MFS_BLOCK && sizeof(MfsChunk) == 64);

/* Records. `size` is the whole record's, a multiple of 8; a name or target fills its end, padded with zeroes, and arg is
   its length. File 1 is the root directory. A file or directory that has no name when the log ends is gone. */
enum {
    MFS_INODE = 1, /* a file there is, or what it is now like. arg: its mode, as in stat(2) */
    MFS_MAP,       /* `count` blocks of it, from block `at` of the file on, are at `disk` (and were nowhere before) */
    MFS_CUT,       /* its blocks from `at` on are gone */
    MFS_TARGET,    /* what a symbolic link says */
    MFS_NAME,      /* a new name in directory `dir`, for ino */
    MFS_UNNAME,    /* a name of directory `dir` is gone */
    MFS_ATTR,      /* an attribute with a name (setxattr), new or in place of what it was: the name, then its value */
    MFS_UNATTR,    /* and one that is gone */
    MFS_PUNCH,     /* `count` blocks from block `at` of the file on are gone, wherever they were: it has a hole there */
    MFS_MARKS,     /* arg: what chattr has marked it with, as Linux has the bits; before any such record none */
};
typedef struct {
    uint16_t type, size;
    uint32_t arg;
    uint64_t ino; /* the directory for NAME and UNNAME */
    union {
        struct { uint64_t size, mtime; uint32_t uid, gid; } inode; /* bytes, or a device's number; nanoseconds since 1970; whose it is. Without the last two (the record is then shorter): root's */
        struct { uint64_t at, disk, count; } map;
        struct { uint64_t at; } cut;
        struct { uint64_t at, count; } punch;
        struct { char s[8]; } target;
        struct { uint64_t ino; char s[8]; } name;
        struct { char s[8]; } unname;
        struct { uint64_t size; char s[8]; } attr; /* the value's */
        struct { char s[8]; } unattr;
    } u;
} MfsRec;
#endif
