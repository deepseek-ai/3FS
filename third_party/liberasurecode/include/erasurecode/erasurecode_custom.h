#ifndef _ERASURECODE_CUSTOM_H_
#define _ERASURECODE_CUSTOM_H_

#include "erasurecode_stdinc.h"
#include "erasurecode_version.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fragment_external_metadata
{
  uint32_t idx;
  uint32_t size;
} fragment_external_metadata_t;

int liberasurecode_reconstruct_fragment_external(int desc,
        char **available_fragments, fragment_external_metadata_t *metas,
        int num_fragments, uint64_t fragment_len,
        int destination_idx,
        char* out_fragment, fragment_external_metadata_t *out_meta);

#ifdef __cplusplus
}
#endif

#endif  // _ERASURECODE_CUSTOM_H_
