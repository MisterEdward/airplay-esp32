# SPDX-License-Identifier: GPL-3.0-or-later
"""Stamp the firmware when building, even if CMake did not reconfigure."""
from datetime import datetime, timezone
import os
from pathlib import Path
import subprocess
import sys


def revision(root):
    def git(*args):
        return subprocess.check_output(['git', *args], cwd=root,
                                       stderr=subprocess.DEVNULL, text=True).strip()

    try:
        # A source archive unpacked inside another repo has no revision.
        if git('rev-parse', '--show-prefix'):
            return 'unknown'
        head = git('rev-parse', '--short', 'HEAD')
        # Include staged edits, tracked submodule changes and new build inputs.
        # Ignore untracked personal notes and OS metadata inside dependencies.
        changes = git('status', '--porcelain', '-uno', '--ignore-submodules=untracked')
        new = git('ls-files', '--others', '--exclude-standard', '--',
                  'main', 'components', 'cmake', 'data', 'sdkconfig.defaults*')
        return head + ('-dirty' if changes or new else '')
    except (OSError, subprocess.CalledProcessError):
        return 'unknown'


def write_header(root, dest):
    stamp = datetime.fromtimestamp(int(os.environ['SOURCE_DATE_EPOCH']), timezone.utc) \
        if 'SOURCE_DATE_EPOCH' in os.environ else datetime.now(timezone.utc)
    content = ('// SPDX-License-Identifier: GPL-3.0-or-later\n'
               f'#define FABLE_COMMIT "{revision(root)}"\n'
               f'#define FABLE_BUILD_TIME "{stamp:%Y-%m-%dT%H:%M:%SZ}"\n')
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(content, encoding='ascii')


if 'Import' in globals():  # PlatformIO executes SCons, not IDF's Ninja targets.
    Import('env')
    write_header(Path(env.subst('$PROJECT_DIR')),
                 Path(env.subst('$BUILD_DIR')) / 'config' / 'fable_revision.h')
elif __name__ == '__main__':
    write_header(Path(__file__).resolve().parents[1], Path(sys.argv[1]))
