/* FNV-1a 64 as the host's texture cache uses it (ffxhost.cpp, Fnv): started at a given value. Built by build_fnv.ps1. */
#include <stdint.h>
#include <stddef.h>
__declspec(dllexport) uint64_t fnv64(const uint8_t* b, size_t n, uint64_t h) {
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}
