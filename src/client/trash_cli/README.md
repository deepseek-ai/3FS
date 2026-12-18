# trash_cli

`trash_cli` moves files, directories, and symbolic links into a user's 3FS trash. A cleanup service can submit multiple paths in one request and read the result for each path as JSON. `trash_cleaner` removes expired buckets later.

## Usage

Preview a move with `--debug`. Omit `--debug` to perform it.

```sh
trash_cli \
  --trash-root /hf3fs-example/prod/trash \
  --user alice \
  --expire-seconds 604800 \
  --path /hf3fs-example/prod/alice/exp/old_dir \
  --debug
```

| Option | Meaning |
| --- | --- |
| `--trash-root` | Absolute path to the trash root. The user's directory must already exist under it. |
| `--user` | Name of the user's trash directory. Its owner UID and GID determine the identity used for moves. |
| `--expire-seconds` | Retention period from 3,600 to 2,592,000 seconds inclusive (one hour to 30 days). |
| `--name` | Optional bucket label of 1 to 215 ASCII letters, digits, or underscores. The default label reflects the retention period, such as `7d` or `3h`. |
| `--path` | Absolute source path. Supply at least one and repeat the flag for additional paths. |
| `--debug` | Validate the request, look up the user's trash directory, and print proposed destinations without creating a bucket or moving entries. |

## Results and retention

After argument parsing, the command writes a JSON object to standard output. A successful preview might return the following result.

```json
{
  "status": "ok",
  "trash_root": "/hf3fs-example/prod/trash",
  "user": "alice",
  "bucket": "7d-20260903_1430-20260910_1440",
  "items": [
    {
      "path": "/hf3fs-example/prod/alice/exp/old_dir",
      "status": "ok",
      "trash": "/hf3fs-example/prod/trash/alice/7d-20260903_1430-20260910_1440/old_dir"
    }
  ]
}
```

**Check each `items[].status` even when the command exits successfully.** A job-level error sets the top-level `status` to an error message and exits with code 1. Once moves begin, a failed move leaves the source in place, sets the item's `status` to an error message and `trash` to `null`, and lets other moves continue. A name collision can change the final destination from the preview.

Buckets use `<label>-<begin>-<end>` with timestamps in UTC+8 formatted as `%Y%m%d_%H%M`. The start rounds down to a ten-minute boundary. The end adds the retention period and ten minutes to that start so that rounding does not cause early cleanup.

## Paths and permissions

All source paths must be absolute UTF-8 paths without `..` components. Each component must fit within 255 bytes. The command rejects paths lexically inside the trash root. This check does not resolve intermediate symbolic links. The source and trash must be on the same filesystem.

For a final symbolic link, the command moves **only the link**, even when the path ends in `/`. It checks the entry with `AT_SYMLINK_NOFOLLOW` and passes the parent directory and entry name to `HF3FS_IOC_MOVE`. The user needs permission to move the entry in its parent directory. The target is left untouched.

The command obtains the target UID and GID from `<trash-root>/<user>` without requiring an account lookup inside the container. Root-owned user trash directories are rejected. For a real move, a privileged process clears supplementary groups, sets the GID, and then sets the UID before creating or opening the bucket. Meta checks permissions using that user's identity. An unprivileged user can run an unprivileged copy for their own account.

## Deployment

**Restrict privileged execution to the trusted cleanup service.** Anyone able to run a privileged copy can select another user's trash directory and request moves as that user. Keep the binary in a private, administrator-controlled directory accessible only to the service. Keep it out of shared executable directories and the general `PATH`. The service must control the trash root and verify that the selected directory belongs to the intended user.

The service needs permission to switch UID and GID. When a privileged `trash_cli` switches UID and GID to move entries on a 3FS FUSE mount, that FUSE mount must enable `allow_other = true` (single-host demo configs default to `allow_other = false`, which returns `EACCES` after dropping privileges). A root process in a restricted container can use the required capabilities. For a dedicated service executable, grant `CAP_SETUID` and `CAP_SETGID` only after restricting access to the binary and its parent directory.

```sh
sudo setcap cap_setuid,cap_setgid+ep /path/to/trash_cli
```

A root-owned executable with setuid and setgid bits also supports identity switching. Apply the same access restrictions to this installation.

## Build and test

```sh
cargo build --release -p trash_cli
cargo test -p trash_cli
```

The `TEST_FUSE_SUDO` stage of the [FUSE test runner](../../../tests/fuse/run.sh) runs the [integration tests](../../../tests/fuse/test_trash_cli.py) on a mounted 3FS filesystem.
