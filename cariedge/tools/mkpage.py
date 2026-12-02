#!/usr/bin/env python3
"""Turns src/page.html into src/page.inc (a C string), so the build needs no extra tools.
Run after editing the page:  python3 tools/mkpage.py"""
import os
here = os.path.dirname(os.path.abspath(__file__))
def make():
    out = ['/* generated from page.html by tools/mkpage.py: do not edit */']
    for line in open(os.path.join(here, '..', 'src', 'page.html'), encoding='utf-8').read().split('\n'):
        out.append('"' + line.replace('\\', '\\\\').replace('"', '\\"') + '\\n"')
    return '\n'.join(out) + '\n'
if __name__ == '__main__':
    open(os.path.join(here, '..', 'src', 'page.inc'), 'w', encoding='utf-8').write(make())
