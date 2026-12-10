#!/usr/bin/env python3
"""Self-test of deploy/negative-controls.py: a mutant whose tree does not
compile is ERROR with the compiler's message, never HOLDS or NOT SHOWN, while
a real mutant still gets its verdict.

The non-compiling mutants are fixtures of this test only, added to the
runner's table at run time (never to its MUTANTS dict). Usage:
  test-negative-controls-build.py WORKDIR [RUNNER]
RUNNER defaults to the negative-controls.py beside this file (pass another
copy to show the defect on it). Exit 0 when every expectation holds.
"""
import concurrent.futures
import importlib.util
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
work = Path(sys.argv[1]).resolve()
runner = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else here / 'negative-controls.py'
spec = importlib.util.spec_from_file_location('negative_controls', runner)
nc = importlib.util.module_from_spec(spec)
sys.path.insert(0, str(here.parent / 'tests'))
spec.loader.exec_module(nc)

FIXTURES = {
    # The package itself does not compile: an undefined identifier.
    'fixture_no_compile': ('publication.go', 'func publishHead(state, expected, next string) error {\n',
                           'var _ = undefinedByFixture\n\nfunc publishHead(state, expected, next string) error {\n', ['go:TestTailBuffer']),
    # Only the test files do not compile: `go build` passes, `go test` fails to build.
    'fixture_test_no_compile': ('spaceloop_test.go', 'func TestSpaceReclaimOrder(t *testing.T) {\n',
                                'func TestSpaceReclaimOrder(t *testing.T) {\n\tundefinedByFixture()\n', ['go:TestSpaceReclaimOrder']),
}
REAL = 'vl_trim_every_write'
EXPECT = {'fixture_no_compile': 'ERROR', 'fixture_test_no_compile': 'ERROR', REAL: 'HOLDS'}

for k, v in FIXTURES.items():
    assert k not in nc.MUTANTS
    nc.MUTANTS[k] = v
work.mkdir(parents=True, exist_ok=True)
with concurrent.futures.ThreadPoolExecutor(len(EXPECT)) as pool:
    results = list(pool.map(lambda n: nc.run(n, work, here.parent, None), EXPECT))
passed = 0
for name, verdict, detail in results:
    ok = verdict == EXPECT[name] and (verdict != 'ERROR' or 'undefinedByFixture' in detail)
    passed += ok
    print(f'{"PASS" if ok else "FAIL"} {name}: expected {EXPECT[name]}, got {verdict}: {detail}')
print(f'total={len(results)} passed={passed} failed={len(results) - passed}')
sys.exit(0 if passed == len(results) else 1)
