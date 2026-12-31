"""Check indexed CIR merge and wire round-trip without enabling LTO in AIRcc."""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
fe = root / 'c23' / 'frontend'
with tempfile.TemporaryDirectory(prefix='air-full-vis-') as tmp:
    exe = pathlib.Path(tmp) / 'full-visibility'
    # The full-CIR adapter is not linked into the ordinary native driver.
    # Compile only this test target; do not extend the production bootstrap.
    subprocess.run([sys.argv[1], '-std=gnu11', '-O1', '-ffunction-sections',
                    '-fdata-sections', '-I' + str(root / 'include'), '-I' + str(fe),
                    root/'tests/c23/full_visibility_index.c',
                    *(fe / name for name in ('cir.c', 'common.c', 'cir_full_lto.c',
                                             'cir_full_artifact.c', 'cir_lto.c')),
                    '-Wl,--gc-sections', '-o', exe], check=True)
    subprocess.run([exe], check=True)
