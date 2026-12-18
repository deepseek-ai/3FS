#define _GNU_SOURCE
#include <link.h>
#include <stdlib.h>
#include <string.h>

unsigned int la_version(unsigned int version) {
  (void)version;
  return LAV_CURRENT;
}

char *la_objsearch(const char *name, uintptr_t *cookie, unsigned int flag) {
  (void)cookie;
  (void)flag;
  const char *base = strrchr(name, '/');
  base = base ? base + 1 : name;
  /* ISA-L is embedded; even an in-wheel shared copy must not be loaded. */
  if (strncmp(base, "libisal", 7) == 0) {
    return NULL;
  }
  int bundled = 0;
  const char *names = getenv("HF3FS_WHEEL_LIBRARIES");
  while (names && *names) {
    const char *end = strchr(names, ':');
    size_t length = end ? (size_t)(end - names) : strlen(names);
    if (strlen(base) == length && strncmp(base, names, length) == 0) {
      bundled = 1;
    }
    names = end ? end + 1 : NULL;
  }
  if (!bundled) {
    return (char *)name;
  }
  /* Allow name lookup, but reject bundled libraries resolved outside the wheel. */
  if (base == name) {
    return (char *)name;
  }
  const char *root = getenv("HF3FS_WHEEL_ROOT");
  if (!root || strncmp(name, root, strlen(root)) != 0 || name[strlen(root)] != '/') {
    return NULL;
  }
  return (char *)name;
}
