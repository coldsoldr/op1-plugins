#!/usr/bin/env python3
"""Copy the coop plugins' sources and the coop SDK headers from a co-op checkout, unchanged.

    python tools/sync_coop.py ../co-op                       every plugin and the SDK, from the checkout's HEAD
    python tools/sync_coop.py ../co-op REV                   the same from a commit, tag or branch
    python tools/sync_coop.py ../co-op REV --only abyss,prism    only those plugins (and plugins/shared), SDK untouched

Takes the tracked files only (git archive: no build output, no __pycache__) of firmware/plugins/<name> for every plugin
in tools/plugins.py, firmware/plugins/shared (the kernels plugins list as ../shared/...) and
firmware/sdk/{coop_plugin.h, coop_screen.h, coop_fx_screen.h}, replaces plugins/<name>, plugins/shared and coop-sdk/
with them, and writes the commit into plugins/COOP_SOURCE. With --only, the named plugins and plugins/shared come from
REV and the rest stay as they are (COOP_SOURCE gets a line for them), so a new plugin can ship without moving the ones
already played on an OP-1. The sources are the coop ones byte for byte: fix a plugin in co-op, then sync here.
"""
import io
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'tools'))
import plugins as table  # noqa: E402

SDK_FILES = ('coop_plugin.h', 'coop_screen.h', 'coop_fx_screen.h')


def git(coop, *args):
    return subprocess.run(['git', '-C', str(coop), *args], check=True, stdout=subprocess.PIPE).stdout


def extract(coop, rev, path, dest, strip):
    data = git(coop, 'archive', '--format=tar', rev, path)
    with tarfile.open(fileobj=io.BytesIO(data)) as tar:
        for m in tar.getmembers():
            parts = Path(m.name).parts[strip:]
            if not parts or not m.isfile():
                continue
            out = dest.joinpath(*parts)
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(tar.extractfile(m).read())


def main():
    args = sys.argv[1:]
    only = None
    if '--only' in args:
        i = args.index('--only')
        if i + 1 >= len(args):
            sys.exit(__doc__)
        only = [n for n in args[i + 1].split(',') if n]
        del args[i:i + 2]
        unknown = [n for n in only if n not in table.PLUGINS]
        if unknown:
            sys.exit(f'not in tools/plugins.py: {", ".join(unknown)}')
    if len(args) not in (1, 2):
        sys.exit(__doc__)
    coop = Path(args[0]).resolve()
    rev = git(coop, 'rev-parse', args[1] if len(args) == 2 else 'HEAD').decode().strip()
    for name in only or table.PLUGINS:
        dest = REPO / 'plugins' / name
        if dest.exists():
            shutil.rmtree(dest)
        extract(coop, rev, f'firmware/plugins/{name}', REPO / 'plugins', 2)
    shared = REPO / 'plugins' / 'shared'
    if shared.exists():
        shutil.rmtree(shared)
    extract(coop, rev, 'firmware/plugins/shared', REPO / 'plugins', 2)
    source = REPO / 'plugins' / 'COOP_SOURCE'
    if only:
        lines = [l for l in source.read_text(encoding='utf-8').splitlines() if l and not l.startswith('only ')]
        lines.append(f'only {",".join(only)},shared: coldsoldr/co-op {rev} (tools/sync_coop.py --only)')
        source.write_bytes(('\n'.join(lines) + '\n').encode())
        print(f'synced {", ".join(only)} and plugins/shared from co-op {rev[:7]}')
        return
    sdk = REPO / 'coop-sdk'
    for f in SDK_FILES:
        (sdk / f).write_bytes(git(coop, 'show', f'{rev}:firmware/sdk/{f}'))
    source.write_bytes((f'coldsoldr/co-op {rev}\nfirmware/plugins/<name>, firmware/plugins/shared and firmware/sdk, '
                        f'copied unchanged by tools/sync_coop.py\n').encode())
    print(f'synced {len(table.PLUGINS)} plugins, plugins/shared and the coop SDK from co-op {rev[:7]}')

if __name__ == '__main__':
    main()
