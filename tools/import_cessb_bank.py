#!/usr/bin/env python3
"""Import the x6200_bb_fw v1.1.1 CESSB correction bank as a plain C header.

Reads App/SDR/sdr_cessb_filters.h from a local copy of the pinned upstream
release (https://github.com/gdyuldin/x6200_bb_fw, tag v1.1.1), verifies its
exact SHA-256 and git blob id, and renders src/tx_cessb_bbfw_bank.h. The
coefficient tokens and the row metric table are copied verbatim; only the CMSIS
include, the float32_t type and the identifier names change. The upstream file
is parsed as text: no upstream code is executed. Standard library only.

    # write (default output: src/tx_cessb_bbfw_bank.h next to this tool)
    python3 tools/import_cessb_bank.py --upstream /path/to/x6200_bb_fw
    # verify the committed header is exactly what the pinned input renders to
    python3 tools/import_cessb_bank.py --upstream /path/to/x6200_bb_fw --check
    # without an upstream copy: tokens match the pinned digest, layout canonical
    python3 tools/import_cessb_bank.py --verify-header src/tx_cessb_bbfw_bank.h
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import sys
import tempfile

UPSTREAM = {
    'url': 'https://github.com/gdyuldin/x6200_bb_fw',
    'tag': 'v1.1.1',
    'commit': '5788664fa8727295f4b875f08e3e224925bf0492',
    'path': 'App/SDR/sdr_cessb_filters.h',
    'blob': '3078b54aa12c6f52d8b99a4c98b46e4e9c06b1ff',
    'sha256': '1d30314184ea21358b52e05563bf550c75fd906ae519b8061e91a47f153edd7a',
    'generator': 'tools/gen_cessb_filters.py',
    'generator_blob': '6601bd023e38b8a07bef471c9d1f2f2ac8764402',
    # sha256 of token_stream() for the pinned file: lets a checkout without the
    # upstream input prove the committed coefficients are exactly upstream's.
    'coefficients_sha256': 'eefb50e2fc709f960f0455ba05e9329d0d3a5eca0890e95abca3f7c1412658c0',
}
DEFINES = {'NUM_TAPS': 129, 'ROWS': 21, 'MIN_WIDTH_HZ': 2500,
           'MAX_WIDTH_HZ': 4500, 'WIDTH_STEP_HZ': 100}
LOCAL_NAMES = {'NUM_TAPS': 'TAPS', 'ROWS': 'ROWS', 'MIN_WIDTH_HZ': 'MIN_WIDTH_HZ',
               'MAX_WIDTH_HZ': 'MAX_WIDTH_HZ', 'WIDTH_STEP_HZ': 'WIDTH_STEP_HZ'}
COEFFS_PER_LINE = 6  # upstream generator layout, kept for line-by-line review
TOKEN = re.compile(r'[-+]?(?:\d+\.\d*|\.\d+|\d+)(?:[eE][-+]?\d+)?f')
DEFAULT_OUTPUT = Path(__file__).resolve().parents[1] / 'src' / 'tx_cessb_bbfw_bank.h'


def git_blob_id(data):
    return hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()


def verify_identity(data):
    """Refuse anything but the exact pinned upstream bytes."""
    digest = hashlib.sha256(data).hexdigest()
    if digest != UPSTREAM['sha256']:
        raise ValueError(f'SHA-256 mismatch: {digest} != pinned {UPSTREAM["sha256"]}')
    blob = git_blob_id(data)
    if blob != UPSTREAM['blob']:
        raise ValueError(f'git blob mismatch: {blob} != pinned {UPSTREAM["blob"]}')


def _rows(body, expected_rows, expected_taps):
    rows = [TOKEN.findall(row) for row in re.findall(r'\{([^{}]*)\}', body)]
    if len(rows) != expected_rows or any(len(r) != expected_taps for r in rows):
        raise ValueError(f'expected {expected_rows} rows of {expected_taps} coefficients, '
                         f'found {[len(r) for r in rows]}')
    return rows


def parse_upstream(text):
    """Return (row metric lines, coefficient token rows) from the upstream header."""
    for name, value in DEFINES.items():
        if not re.search(rf'^#define SDR_CESSB_FILTER_{name} {value}u$', text, re.M):
            raise ValueError(f'SDR_CESSB_FILTER_{name} is not {value}u')
    table = re.search(r'^ \* row  W_hz  f_p_hz  f_s_hz  ripple_db  stop_db\n((?: \*\s+\d.*\n)+)', text, re.M)
    if not table:
        raise ValueError('row metric table not found')
    metrics = table.group(1).splitlines()
    start = text.index('sdr_cessb_coeffs[SDR_CESSB_FILTER_ROWS][SDR_CESSB_FILTER_NUM_TAPS] = {')
    body = text[text.index('{', start) + 1:text.index('\n};', start)]
    return metrics, _rows(body, DEFINES['ROWS'], DEFINES['NUM_TAPS'])


def parse_rendered(text):
    """Return (row metric lines, coefficient token rows) from a rendered header."""
    table = re.search(r'^ \* row  W_hz  f_p_hz  f_s_hz  ripple_db  stop_db\n((?: \*\s+\d.*\n)+)', text, re.M)
    if not table:
        raise ValueError('row metric table not found')
    start = text.index('tx_cessb_bbfw_coeffs[TX_CESSB_BBFW_BANK_ROWS][TX_CESSB_BBFW_BANK_TAPS] = {')
    body = text[text.index('{', start) + 1:text.index('\n};', start)]
    return table.group(1).splitlines(), _rows(body, DEFINES['ROWS'], DEFINES['NUM_TAPS'])


def token_stream(metrics, rows):
    return '\n'.join(metrics) + '\n' + '\n'.join(','.join(row) for row in rows) + '\n'


def verify_rendered(text):
    """Problems with a rendered header (empty list: exact pinned tokens in the
    canonical layout this tool writes)."""
    try:
        metrics, rows = parse_rendered(text)
    except ValueError as error:
        return [str(error)]
    problems = []
    digest = hashlib.sha256(token_stream(metrics, rows).encode('utf-8')).hexdigest()
    if digest != UPSTREAM['coefficients_sha256']:
        problems.append(f'coefficient/table tokens differ from pinned upstream ({digest})')
    if render(metrics, rows) != text:
        problems.append('header is not in the canonical generated layout')
    return problems


def render(metrics, rows):
    u = UPSTREAM
    lines = [
        '/* GENERATED by tools/import_cessb_bank.py from the pinned upstream file below.',
        ' * Do not edit by hand; re-run the tool with --check to verify this file.',
        ' *',
        f' * Source:  {u["url"]}',
        f' *          tag {u["tag"]}, commit {u["commit"]}',
        f' * File:    {u["path"]}',
        f' *          git blob {u["blob"]}',
        f' *          sha256 {u["sha256"]}',
        f' * Made by: upstream {u["generator"]} (git blob {u["generator_blob"]})',
        ' * Author:  Georgy Dyuldin (GitHub gdyuldin, R2RFE).',
        ' * License: GPL-3.0 as distributed upstream (LICENSE.txt is the GNU GPL',
        ' *          version 3 text; no "or later" grant was found). See NOTICE.',
        ' *',
        ' * Coefficient tokens and the row table are copied verbatim (nine',
        ' * significant digits round-trip binary32). Changes: CMSIS include and',
        ' * float32_t removed, identifiers renamed with a TX_CESSB_BBFW_ prefix,',
        ' * this provenance block added.',
        ' *',
        ' * Upstream design: fs=12000 Hz, widths 2500..4500 step 100 Hz, transition',
        ' * 250 Hz, stopband 55 dB, passband ripple 0.1 dB, Remez, unit DC gain,',
        ' * N=129 (64-sample delay). Row W: passband 0..W/2-transition, stopband',
        ' * W/2..fs/2 at DC baseband. The rows are valid ONLY at 12000 Hz.',
        ' *',
        ' * row  W_hz  f_p_hz  f_s_hz  ripple_db  stop_db',
        *metrics,
        ' */',
        '#ifndef X6200_TX_CESSB_BBFW_BANK_H',
        '#define X6200_TX_CESSB_BBFW_BANK_H',
        '',
    ]
    for name, value in DEFINES.items():
        lines.append(f'#define TX_CESSB_BBFW_BANK_{LOCAL_NAMES[name]} {value}u')
    lines += ['', 'static const float tx_cessb_bbfw_coeffs[TX_CESSB_BBFW_BANK_ROWS]'
                  '[TX_CESSB_BBFW_BANK_TAPS] = {']
    for row in rows:
        lines.append('    {')
        for start in range(0, len(row), COEFFS_PER_LINE):
            lines.append('        ' + ', '.join(row[start:start + COEFFS_PER_LINE]) + ',')
        lines.append('    },')
    lines += ['};', '', '#endif', '']
    return '\n'.join(lines)


def convert(upstream_bytes):
    verify_identity(upstream_bytes)
    metrics, rows = parse_upstream(upstream_bytes.decode('utf-8'))
    rendered = render(metrics, rows)
    problems = verify_rendered(rendered)
    if problems:
        raise ValueError('; '.join(problems))
    return rendered


def write_atomically(path, text):
    with tempfile.NamedTemporaryFile('w', encoding='utf-8', dir=path.parent,
                                     prefix=path.name + '.', delete=False) as out:
        out.write(text)
        temporary = Path(out.name)
    os.replace(temporary, path)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--upstream', type=Path, help='root of the pinned x6200_bb_fw tree')
    source.add_argument('--header', type=Path, help='the upstream sdr_cessb_filters.h itself')
    source.add_argument('--verify-header', type=Path,
                        help='check a rendered header against the pinned token digest')
    parser.add_argument('--output', type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument('--check', action='store_true',
                        help='compare with --output instead of writing it')
    args = parser.parse_args(argv)
    if args.verify_header:
        try:
            problems = verify_rendered(args.verify_header.read_text(encoding='utf-8'))
        except OSError as error:
            problems = [str(error)]
        for problem in problems:
            print(f'import_cessb_bank: {args.verify_header}: {problem}', file=sys.stderr)
        if not problems:
            print(f'{args.verify_header}: pinned coefficient digest {UPSTREAM["coefficients_sha256"]}, canonical')
        return 1 if problems else 0
    header = args.header or args.upstream / UPSTREAM['path']
    try:
        rendered = convert(header.read_bytes())
    except (OSError, ValueError) as error:
        print(f'import_cessb_bank: {error}', file=sys.stderr)
        return 2
    if args.check:
        current = args.output.read_text(encoding='utf-8') if args.output.exists() else None
        if current != rendered:
            print(f'import_cessb_bank: {args.output} differs from the pinned upstream bank',
                  file=sys.stderr)
            return 1
        print(f'{args.output}: matches {UPSTREAM["path"]} at {UPSTREAM["commit"]}')
        return 0
    write_atomically(args.output, rendered)
    print(f'wrote {args.output} from {UPSTREAM["path"]} at {UPSTREAM["commit"]}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
