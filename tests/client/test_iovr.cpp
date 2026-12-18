#include <iostream>
#include <unistd.h>

#include "lib/api/hf3fs_fuse_io.h"

using namespace std;

int main(int, char **argv) {
  struct hf3fs_iov iov {};
  struct hf3fs_ior ior {};

  auto path = argv[1];
  char mp[4096];
  hf3fs_extract_mount_point(mp, sizeof(mp), path);

  //  sleep(100000);

  cout << "hf3fs mount point " << mp << endl;

  auto res = hf3fs_iovcreate(&iov, mp, 1 << 30, 1 << 30, 0);
  if (res < 0) {
    cerr << "iov create failed with code " << res << endl;
    abort();
  }

  res = hf3fs_iorcreate(&ior, mp, 100, true, 10, -1);
  if (res < 0) {
    cerr << "ior create failed with code " << res << endl;
    abort();
  }

  sleep(10);

  hf3fs_iordestroy(&ior);
  hf3fs_iovdestroy(&iov);

  return 0;
}
