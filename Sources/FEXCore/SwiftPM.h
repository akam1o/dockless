// Private to FEXCore translation units. SwiftPM's debug macro collides with LogMan::DEBUG.
#pragma once
#undef DEBUG

// FEX deliberately extracts narrow instruction fields from host-sized values.
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wdeprecated-enum-enum-conversion"

#ifdef __cplusplus
// FEXCore is private to the engine. Keep its C++ definitions out of the
// executable's exports and avoid resolving weak template symbols at startup.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <unistd.h>
#pragma GCC visibility push(hidden)
#endif
