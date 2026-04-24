# Mini-UnionFS

A small **Union File System** implementation in C using **FUSE3**.

It mounts two directories into one merged view:
- **lower**: read-only base layer
- **upper**: read-write layer

This project demonstrates core UnionFS behavior such as **copy-on-write (CoW)** and **whiteouts** in a compact, easy-to-study codebase.

## Features

- Two-layer union mount (upper over lower)
- Copy-on-write when modifying lower-layer files
- Whiteout files (`.wh.*`) to represent deletions
- Merged directory listings (`readdir`)
- Broad POSIX operation support (`read`, `write`, `mkdir`, `rename`, `chmod`, `symlink`, etc.)
- Automated integration test script

## Requirements

- Linux
- GCC/Clang
- `fuse3` development package

Ubuntu/Debian:

```bash
sudo apt update
sudo apt install -y libfuse3-dev fuse3 pkg-config
```

## Build

```bash
make
```

This produces the binary:

```bash
./mini_unionfs
```

## Usage

```bash
./mini_unionfs <lower_dir> <upper_dir> <mount_point> [fuse options]
```

Example:

```bash
mkdir -p demo/lower demo/upper demo/mnt
echo "hello from lower" > demo/lower/hello.txt
./mini_unionfs demo/lower demo/upper demo/mnt -f
```

In another terminal:

```bash
cat demo/mnt/hello.txt
```

Unmount:

```bash
fusermount -u demo/mnt
# or: umount demo/mnt
```

## Run Tests

```bash
make test
```

The test suite validates layer precedence, CoW behavior, whiteouts, merged directory reads, and basic filesystem operations.

## Project Files

- `mini_unionfs.c` — filesystem implementation
- `test_unionfs.sh` — automated test suite
- `Makefile` — build/test helpers
- `UnionFS.pdf` — project report/notes

## Notes

- Intended as an educational/minimal UnionFS implementation, not a production filesystem.
- For troubleshooting, run in foreground with FUSE debug options (for example: `-f -d`).
## Authors
Sujoy Sen, Ishaan Sinha, Tahir Shafiq, Ishika Raj
