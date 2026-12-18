#include <isa-l/erasure_code.h>
#include <liberasurecode/erasurecode.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void check(int ok) {
  if (!ok) {
    fprintf(stderr, "static ISA-L regression failed\n");
    abort();
  }
}

static void source_pointer_boundary(void) {
  enum { k = 8, m = 2, length = 64 };
  long page = sysconf(_SC_PAGESIZE);
  check(page > (long)(k * sizeof(unsigned char *)));
  unsigned char *mapping = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(mapping != MAP_FAILED);
  check(mprotect(mapping + page, page, PROT_NONE) == 0);
  // Reading src[k] must fault even if its value is never used.
  unsigned char **sources = (unsigned char **)(mapping + page - k * sizeof(*sources));
  unsigned char input[k][length], parity[m][length], *outputs[m];
  unsigned char matrix[(k + m) * k], tables[k * m * 32];
  for (int i = 0; i < k; ++i) {
    sources[i] = input[i];
    for (int j = 0; j < length; ++j) input[i][j] = (unsigned char)(i * 37 + j);
  }
  for (int i = 0; i < m; ++i) outputs[i] = parity[i];
  gf_gen_rs_matrix(matrix, k + m, k);
  ec_init_tables(k, m, matrix + k * k, tables);
  ec_encode_data(length, k, m, tables, sources, outputs);
  for (int r = 0; r < m; ++r) {
    for (int j = 0; j < length; ++j) {
      unsigned char expected = 0;
      for (int i = 0; i < k; ++i) expected ^= gf_mul(matrix[(k + r) * k + i], input[i][j]);
      check(parity[r][j] == expected);
    }
  }
  check(munmap(mapping, 2 * page) == 0);
}

// Fail even when a matching shared library happens to be installed on the host.
void *__wrap_dlopen(const char *name, int flags) {
  (void)flags;
  fprintf(stderr, "unexpected dlopen: %s\n", name);
  abort();
}

void *__wrap_dlsym(void *handle, const char *name) {
  (void)handle;
  fprintf(stderr, "unexpected dlsym: %s\n", name);
  abort();
}

int __wrap_dlclose(void *handle) {
  (void)handle;
  fprintf(stderr, "unexpected dlclose\n");
  abort();
}

static void roundtrip(ec_backend_id_t backend, size_t length) {
  enum { k = 8, m = 3 };
  struct ec_args args = {.k = k, .m = m, .w = 8, .hd = m, .ct = CHKSUM_NONE};
  check(liberasurecode_backend_available(backend));
  int desc = liberasurecode_instance_create(backend, &args);
  check(desc > 0);
  char *allocation = malloc(length + 1);
  check(allocation != NULL);
  char *input = allocation + 1;
  for (size_t i = 0; i < length; ++i) input[i] = (char)(i * 37 + i / 257);

  char **data = NULL, **parity = NULL;
  uint64_t fragment_len = 0;
  check(liberasurecode_encode(desc, input, length, &data, &parity, &fragment_len) == 0);
  size_t block_len = fragment_len - sizeof(fragment_header_t);
  unsigned char matrix[(k + m) * k], tables[k * m * 32];
  if (backend == EC_BACKEND_ISA_L_RS_VAND) {
    gf_gen_rs_matrix(matrix, k + m, k);
  } else {
    gf_gen_cauchy1_matrix(matrix, k + m, k);
  }
  ec_init_tables(k, m, matrix + k * k, tables);
  unsigned char *sources[k], *expected[m];
  for (int i = 0; i < k; ++i) sources[i] = (unsigned char *)data[i] + sizeof(fragment_header_t);
  for (int i = 0; i < m; ++i) {
    expected[i] = malloc(block_len);
    check(expected[i] != NULL);
  }
  ec_encode_data((int)block_len, k, m, tables, sources, expected);
  for (int i = 0; i < m; ++i) {
    check(memcmp(expected[i], parity[i] + sizeof(fragment_header_t), block_len) == 0);
    free(expected[i]);
  }

  // Drop three data fragments, then three mixed data/parity fragments.
  for (int mixed = 0; mixed < 2; ++mixed) {
    char *available[k];
    int count = 0;
    for (int i = 0; i < k + m; ++i) {
      if (i < (mixed ? m - 1 : m) || (mixed && i == k)) continue;
      available[count++] = i < k ? data[i] : parity[i - k];
    }
    check(count == k);
    char *decoded = NULL;
    uint64_t decoded_len = 0;
    check(liberasurecode_decode(desc, available, k, fragment_len, 1, &decoded, &decoded_len) == 0);
    check(decoded_len == length && memcmp(decoded, input, length) == 0);
    check(liberasurecode_decode_cleanup(desc, decoded) == 0);
    char *reconstructed = malloc(fragment_len);
    check(reconstructed != NULL);
    int missing = mixed ? k : 0;
    check(liberasurecode_reconstruct_fragment(desc, available, k, fragment_len, missing, reconstructed) == 0);
    char *original = mixed ? parity[0] : data[0];
    check(memcmp(reconstructed + sizeof(fragment_header_t), original + sizeof(fragment_header_t), block_len) == 0);
    free(reconstructed);
  }
  check(liberasurecode_encode_cleanup(desc, data, parity) == 0);
  check(liberasurecode_instance_destroy(desc) == 0);
  free(allocation);
}

int main(void) {
  source_pointer_boundary();
  size_t lengths[] = {1, 4099, 1024 * 1024};
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
    roundtrip(EC_BACKEND_ISA_L_RS_VAND, lengths[i]);
    roundtrip(EC_BACKEND_ISA_L_RS_CAUCHY, lengths[i]);
  }
  puts("PASS: ISA-L parity, decode, reconstruction and lifecycle without dlopen/dlsym/dlclose");
  return 0;
}
