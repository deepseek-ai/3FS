#pragma once

// Marks the public API of libhf3fs_kvcache.so. The library is built with hidden visibility, so
// only marked declarations are exported; marking a class also exports its vtable and typeinfo.
#if defined(__GNUC__)
#define HF3FS_KVCACHE_API __attribute__((visibility("default")))
#else
#define HF3FS_KVCACHE_API
#endif
