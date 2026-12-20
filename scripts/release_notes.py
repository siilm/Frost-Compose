"""Extract one Markdown section from CHANGELOG.md and prepare GitHub release metadata."""
import argparse
import os
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
VERSION = r'[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?'


def version_number(value):
    number = value.strip().removeprefix('v')
    if not re.fullmatch(VERSION, number):
        raise ValueError('Expected a version such as 0.3.0 or 0.3.0-rc.1')
    return number


def section(text, version):
    version = version_number(version)
    title = re.compile(rf'##[ \t]+(?:\[v?{re.escape(version)}\]|v?{re.escape(version)})(?:[ \t]+-[ \t]+.+)?[ \t]*')
    headings = []
    fence = None
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if fence:
            if re.fullmatch(r' {0,3}' + fence[0] + '{' + str(len(fence)) + r',}\s*', line):
                fence = None
        elif marker := re.match(r' {0,3}(`{3,}|~{3,})', line):
            fence = marker[1]
        elif re.match(r'^##(?:\s|$)', line):
            headings.append(i)
    matches = [i for i in headings if title.fullmatch(lines[i])]
    if len(matches) != 1:
        raise ValueError(f'CHANGELOG.md must contain exactly one ## [{version}] section')
    start = matches[0]
    end = next((i for i in headings if i > start), len(lines))
    body = '\n'.join(lines[start+1:end]).strip()
    if not re.sub(r'<!--.*?-->', '', body, flags=re.S).strip():
        raise ValueError(f'Empty CHANGELOG.md section: {version}')
    return body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('version', nargs='?', default=os.getenv('RELEASE_VERSION', ''))
    parser.add_argument('--out', type=Path)
    parser.add_argument('--github', action='store_true')
    args = parser.parse_args()
    try:
        version = version_number(args.version)
        body = os.getenv('RELEASE_NOTES_OVERRIDE', '').strip() if args.github else ''
        if not body:
            body = section((ROOT / 'CHANGELOG.md').read_text(encoding='utf-8-sig'), version)
    except ValueError as e:
        parser.error(str(e))
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(body + '\n', encoding='utf-8', newline='\n')
    else:
        print(body)
    if args.github:
        with open(os.environ['GITHUB_OUTPUT'], 'a', encoding='utf-8') as f:
            print(f'version={version}', f'tag=v{version}', 'prerelease=' + str('-' in version).lower(), sep='\n', file=f)


if __name__ == '__main__':
    main()
