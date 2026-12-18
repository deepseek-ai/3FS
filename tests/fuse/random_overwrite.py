import os
import random
import time
import sys
import argparse


def create_file(filename, size):
    """Create a file with random data and return its in-memory copy."""
    print(f"Creating {size//1024//1024}MB file...")
    memory = bytearray(size)

    fd = os.open(filename, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o666)
    # Write the initial contents.
    for i in range(0, size, 1024 * 1024):
        chunk_size = min(1024 * 1024, size - i)
        data = os.urandom(chunk_size)
        os.write(fd, data)
        memory[i : i + chunk_size] = data
    os.close(fd)

    print("File created")
    return memory


def verify_file(fd, memory):
    """Read the entire file and compare it with the in-memory copy."""
    size = len(memory)
    # Read the file in chunks.
    block_size = 1024 * 1024  # 1MB blocks

    for offset in range(0, size, block_size):
        read_size = min(block_size, size - offset)
        file_data = os.pread(fd, read_size, offset)
        expected = bytes(memory[offset : offset + read_size])

        if file_data != expected:
            print(f"ERROR: Verification failed at offset {offset}")
            for i in range(min(len(file_data), len(expected))):
                if file_data[i] != expected[i]:
                    print(
                        f"  First mismatch at {offset+i}: got {file_data[i]:02x}, expected {expected[i]:02x}"
                    )
                    break
            sys.exit(-1)

    print(f"Verification OK - {size//1024//1024}MB data correct")


def modify_file(fd, memory, modify_ratio=0.5):
    """Overwrite randomly selected regions of the file."""
    size = len(memory)
    total_to_modify = int(size * modify_ratio)

    # Split the update across several blocks.
    num_blocks = random.randint(5, 20)  # Choose 5 to 20 blocks.
    modified_bytes = 0

    print(f"Modifying ~{modify_ratio*100:.0f}% of file in {num_blocks} blocks...")

    for _ in range(num_blocks):
        if modified_bytes >= total_to_modify:
            break

        # Pick a random block size and offset.
        block_size = random.randint(
            0, min(8 * 1024 * 1024, total_to_modify - modified_bytes)
        )
        offset = random.randint(0, size - block_size)

        # Write fresh random data.
        data = os.urandom(block_size)
        os.pwrite(fd, data, offset)

        # Update the in-memory copy.
        memory[offset : offset + block_size] = data
        modified_bytes += block_size

    print(f"Modified {modified_bytes//1024//1024}MB in {num_blocks} blocks")


def main():
    # Parse arguments.
    parser = argparse.ArgumentParser(description="File I/O correctness test")
    parser.add_argument(
        "-t",
        "--time",
        type=int,
        default=60,
        help="Test duration in seconds (default: 60)",
    )
    parser.add_argument(
        "-f",
        "--file",
        type=str,
        default="test.dat",
        help="Test file name (default: test.dat)",
    )
    parser.add_argument(
        "-s", "--size", type=int, default=100, help="File size in MB (default: 100)"
    )
    parser.add_argument(
        "--sleep",
        type=float,
        default=1.0,
        help="Sleep time between cycles in seconds (default: 1.0)",
    )
    parser.add_argument(
        "--modify-ratio",
        type=float,
        default=0.5,
        help="Ratio of file to modify (default: 0.5)",
    )
    parser.add_argument(
        "--no-cleanup", action="store_true", help="Keep test file after test"
    )

    args = parser.parse_args()

    filename = args.file
    file_size = args.size * 1024 * 1024
    duration = args.time
    sleep_time = args.sleep
    modify_ratio = args.modify_ratio

    print(f"Test configuration:")
    print(f"  Duration: {duration}s")
    print(f"  File: {filename}")
    print(f"  Size: {args.size}MB")
    print(f"  Sleep: {sleep_time}s")
    print(f"  Modify ratio: {modify_ratio*100:.0f}%")
    print()

    # 1. Create the initial file.
    memory = create_file(filename, file_size)

    # Open the file.
    fd = os.open(filename, os.O_RDWR)

    try:
        start_time = time.time()
        cycle = 0

        while time.time() - start_time < duration:
            cycle += 1
            print(f"\n--- Cycle {cycle} ---")

            # 2. Sleep
            print(f"Sleeping {sleep_time}s...")
            time.sleep(sleep_time)

            # 3. Read and verify the contents.
            print("Reading and verifying...")
            verify_file(fd, memory)

            # 4. Overwrite random regions.
            # Vary the fraction of bytes written around modify_ratio.
            actual_ratio = random.uniform(
                max(0.1, modify_ratio - 0.2), min(0.9, modify_ratio + 0.2)
            )
            modify_file(fd, memory, actual_ratio)

            # 5. Read and verify the updated contents.
            print("Verifying after modification...")
            verify_file(fd, memory)

            elapsed = time.time() - start_time
            print(f"Cycle {cycle} completed, elapsed: {elapsed:.1f}s")

        # The test passed.
        total_time = time.time() - start_time
        print(f"\nSUCCESS! {cycle} cycles completed in {total_time:.1f}s")

    finally:
        # Clean up.
        os.close(fd)

        if not args.no_cleanup:
            os.remove(filename)
            print(f"File {filename} deleted")
        else:
            print(f"File {filename} kept")


if __name__ == "__main__":
    main()
