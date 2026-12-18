import os
import sys
import errno
import math

def assert_no_data(func, *args, **kwargs):
    try:
        func(*args, **kwargs)
        raise AssertionError("Expected ENODATA, but no exception was raised")
    except OSError as e:
        assert e.errno == errno.ENODATA, f"Expected ENODATA, got {e}"

def assert_error(func, *args, **kwargs):
    try:
        func(*args, **kwargs)
        raise AssertionError("Expected error, but no exception was raised")
    except OSError as e:
        pass

# Set physical size: setxattr hf3fs.physical_size physize_size
# Clear physical size: removexattr hf3fs.physical_size
#
# If physical_size is set, then stat.st_blocks will use the physical size instead of the file length.
# This allows statistical tools like du -sh to work correctly
def test_hf3fs_physical_size(test_dir):
    print(f"Testing in directory: {test_dir}")
    attr_name = "hf3fs.physical_size"

    # 1. Directories and symbolic links
    test_dir_path = os.path.join(test_dir, 'test_dir')
    test_symlink = os.path.join(test_dir, 'test_symlink')

    # Create the directory and symlink.
    os.mkdir(test_dir_path)
    os.symlink(test_dir_path, test_symlink)

    print("Testing directory:")
    assert_error(os.getxattr, test_dir_path, attr_name)
    assert_error(os.setxattr, test_dir_path, attr_name, b'1024')

    print("Testing symlink:")
    assert_error(os.getxattr, test_symlink, attr_name, follow_symlinks=False)
    assert_error(os.setxattr, test_symlink, attr_name, b'1024', follow_symlinks=False)

    # 2. Regular files
    test_file = os.path.join(test_dir, 'test_file')
    open(test_file, 'w').close()

    print("Testing file:")
    assert_no_data(os.getxattr, test_file, attr_name)

    # Check decimal input.
    print("Testing decimal value:")
    os.setxattr(test_file, attr_name, b'1024')
    value = os.getxattr(test_file, attr_name)
    print(f"Set and get value: {value}")
    assert value == b'1024', f"Expected b'1024', got {value}"

    # Check hexadecimal input.
    print("Testing hexadecimal value:")
    os.setxattr(test_file, attr_name, b'0x400')
    value = os.getxattr(test_file, attr_name)
    print(f"Set and get value: {value}")
    assert int(value) == 1024, f"Expected 1024, got {value}"

    # Increase the physical size and check st_blocks.
    print("Testing increased physical size and st_blocks:")
    physical_size = 1024 * 1024  # 1MB
    os.setxattr(test_file, attr_name, str(physical_size).encode())
    # Read the file attributes.
    stat_result = os.stat(test_file)
    expected_blocks = math.ceil(physical_size / 512)
    actual_blocks = stat_result.st_blocks
    print(f"Physical size set to: {physical_size}")
    print(f"Expected blocks: {expected_blocks}")
    print(f"Actual blocks: {actual_blocks}")
    assert actual_blocks == expected_blocks, f"Expected {expected_blocks} blocks, got {actual_blocks}"

    # Clear the attribute.
    print("Testing clear attribute:")
    os.removexattr(test_file, attr_name)
    assert_no_data(os.getxattr, test_file, attr_name)

    # Check invalid input.
    assert_error(os.setxattr, test_file, attr_name, b'invalid value')

    # Clean up.
    os.remove(test_file)
    os.remove(test_symlink)
    os.rmdir(test_dir_path)

    print("All tests completed successfully.")

if __name__ == '__main__':
    if len(sys.argv) != 2:
        print("Usage: python script.py <test_directory>")
        sys.exit(1)

    test_dir = sys.argv[1]
    if not os.path.isdir(test_dir):
        print(f"Error: {test_dir} is not a valid directory")
        sys.exit(1)

    test_hf3fs_physical_size(test_dir)
