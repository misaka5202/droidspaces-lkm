#!/usr/bin/env python3
"""Emit the KMI matrix JSON for the build workflow.

Kept as a file rather than inline in the workflow: a multi-line python3 -c
inside a YAML block scalar has to be indented consistently, and getting that
wrong turns the python body into YAML keys.

Usage: make_matrix.py "<comma,separated,kmis>"
"""
import json
import sys

DEFAULT_KMIS = [
    'android12-5.10',
    'android13-5.10',
    'android13-5.15',
    'android14-5.15',
    'android14-6.1',
    'android15-6.6',
    'android16-6.12',
]

# Pinned digests for the last known-good DDK image (tag 20260828, pushed
# 2026-12-22). The tag was overwritten upstream with an image that no longer
# carries /opt/ddk/kdir, so we resolve by digest to avoid the regression.
DDK_DIGESTS = {
    'android12-5.10': 'sha256:272ada1e61c525116032246df2a790d1ccec1804b7a9e0b09203c5e650dcb78e',
    'android13-5.10': 'sha256:e5ce038ba38408ad26aae1f2622cfb44dfbf6634b025bf197aa08beac0794f5b',
    'android13-5.15': 'sha256:9e68cd9fcab748584755d31ba88ef134efc938dbde17f258c2652315f6cd81cd',
    'android14-5.15': 'sha256:bbf697a8fe995704268eef710921c9d2ea4f146954690d7ea97887f3a4014a6a',
    'android14-6.1':  'sha256:1dd6ac340b627a90a4031d6d0df6b129d8cc949b139fb56032c898f023d3d5d3',
    'android15-6.6':  'sha256:51159bc935c75a282fc65bc87e02f16bd098d1cdf55dc558c4fdd0fcf7a132e2',
    'android16-6.12': 'sha256:fd3ec5cc71d7f2716212e9df8d5674a9afe68fb769282fcac87b83f207f949ee',
}

raw = (sys.argv[1] if len(sys.argv) > 1 else '').strip()
if raw:
    items = [k.strip() for k in raw.split(',') if k.strip()]
else:
    items = DEFAULT_KMIS

matrix = {'include': [{'kmi': k, 'digest': DDK_DIGESTS[k]} for k in items]}
print(json.dumps(matrix))
"""