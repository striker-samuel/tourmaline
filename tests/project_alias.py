# SPDX-License-Identifier: MIT
"""Project paths for CLI tests that resolve existing scene files."""
import os
from pathlib import Path


def project_alias(root):
    """Use an 8.3 spelling like Windows CI, or a directory symlink on POSIX."""
    if os.name == "nt":
        import ctypes
        buf = ctypes.create_unicode_buffer(32768)
        size = ctypes.windll.kernel32.GetShortPathNameW(str(root), buf, len(buf))
        if 0 < size < len(buf) and buf.value != str(root):
            alias = Path(buf.value)
        else:
            # Short names can be disabled on this volume.
            alias = root.with_name(root.name.swapcase())
            if not alias.exists():
                return root
    else:
        alias = root.with_name("alias")
        alias.symlink_to(root, target_is_directory=True)
    assert alias.samefile(root)
    return alias
