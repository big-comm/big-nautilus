import os
import shutil
import sys
from pathlib import Path

build_dir = Path(sys.argv[1])
locale_dir = Path(sys.argv[2])
languages = sys.argv[3].split(",")
domain = sys.argv[4]
install_prefix = Path(os.environ["MESON_INSTALL_DESTDIR_PREFIX"])

if locale_dir.is_absolute():
    locale_dir = locale_dir.relative_to(os.environ["MESON_INSTALL_PREFIX"])

for language in languages:
    destination = install_prefix / locale_dir / language / "LC_MESSAGES"
    destination.mkdir(parents=True, exist_ok=True)
    shutil.copy2(build_dir / f"{domain}-{language}.mo",
                 destination / f"{domain}.mo")
