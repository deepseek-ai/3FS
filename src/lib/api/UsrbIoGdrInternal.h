#pragma once

#include <stdbool.h>

#include "lib/api/hf3fs_usrbio.h"

#ifdef __cplusplus
extern "C" {
#endif

bool hf3fs_iov_is_gdr_internal(const struct hf3fs_iov *iov);

#ifdef __cplusplus
}
#endif
