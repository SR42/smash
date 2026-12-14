// smash/src/sysguard/table.h — layout of the generated syscall-guard tables.
//
// The tables (src/sysguard/gen/<os>_<arch>.inc) are generated from syscall
// descriptions by tools/sysguard/gen_table.py; see agents/syscall-guard.md.
// They say, for every syscall variant, where the user memory the kernel
// touches is: which arguments are pointers, what they point to (blobs,
// NUL-terminated strings, structs holding more pointers at fixed offsets,
// arrays, unions), and where each pointee's length comes from.
#pragma once

#include <cstdint>

namespace smash {
namespace sysguard {
namespace gen {

enum Kind : uint8_t {
    kBlob = 0,    // no pointers inside; size bytes (or -1: unknown)
    kStr = 1,     // NUL-terminated string
    kPtr = 2,     // a pointer-sized user pointer; a = pointee type; opt = may be NULL
    kStruct = 3,  // n fields from kFields[a] (only the ones holding pointers)
    kArray = 4,   // elements of type a, b bytes each, count (or -1: from a len, else NULL-terminated)
    kUnion = 5,   // n variants from kVariants[a]; the guard applies every variant
};

// Where a pointee's length comes from.
enum LenSrc : uint8_t {
    kLenNone = 0,
    kLenArg = 1,       // syscall argument i (low w bytes)
    kLenArgDeref = 2,  // *(uint{8w}_t*) syscall argument i  (socklen_t* inout)
    kLenField = 3,     // the enclosing struct's field at off, w bytes
};

struct Len {
    uint8_t src;
    uint8_t w;
    uint8_t i;
    int32_t off;
    uint32_t unit;  // bytes per count
};

struct Type {
    uint8_t kind;
    uint8_t opt;
    uint16_t n;
    int32_t size;  // -1: variable
    uint32_t a;
    int32_t b;     // array: element size (-1: variable)
    int32_t count;
};

struct Field {
    int32_t off;
    uint32_t t;
    Len len;
};

struct Arg {
    uint8_t i;
    uint32_t t;
    Len len;
};

// A variant applies when every key matches: the low w bytes of argument arg
// equal val (the ioctl command, a setsockopt level / optname, an fcntl cmd).
struct Key {
    uint8_t arg;
    uint8_t w;
    uint64_t val;
};

// fd categories: the file type fstat reports for an fd (kCatOther: no type
// bits, an anon inode such as an eventfd).
enum FdCat : uint8_t {
    kCatReg = 1,
    kCatDir = 2,
    kCatChr = 4,
    kCatBlk = 8,
    kCatFifo = 16,
    kCatSock = 32,
    kCatLnk = 64,
    kCatOther = 128,
};

// A variant applies only if argument arg is an fd whose category is in cats
// and, for a socket, whose family (SO_DOMAIN) is domain (-1: any). From the
// calls that create the variant's fd kind (tools/sysguard/gen_table.py): a
// /dev path opened is a device, socket(AF_X, ...) a socket of family AF_X.
struct Cond {
    uint8_t arg;
    uint8_t cats;
    int16_t domain;
};

struct Call {
    uint16_t nr;
    uint32_t key0;
    uint8_t nkeys;
    uint32_t arg0;
    uint8_t nargs;
    uint32_t cond0;
    uint8_t nconds;  // 0: applies to every fd
};

// Variants of one syscall number: kCalls[first, first + n). first ==
// kUnknownNr: the descriptions do not know this number (the guard's
// fallback applies). A known number with n == 0 takes no user memory.
struct NrRange {
    uint32_t first;
    uint32_t n;
};
inline constexpr uint32_t kUnknownNr = 0xFFFFFFFFu;

}  // namespace gen
}  // namespace sysguard
}  // namespace smash
