# python3 craft_metadata.py <dxil_assemble>: containers whose metadata is no shader's, each from one of the crafted
# programs with one edit. The usage mask programs draw as they are.
import pathlib
import re
import subprocess
import sys
import tempfile

TESS_FACTOR = r'"SV_TessFactor", i8 9, i8 25, !14, i8 0, i32 3, '
COLOR_OUT = r'(!9 = !\{i32 1, !"COLOR", i8 9, i8 0, !10, i8 2), i32 1, i8 4, i32 1, '
TARGET = r'"SV_Target", i8 9, i8 16, !9, i8 0, i32 1, i8 4, i32 0, i8 0, '
HULL_STATE = r'i32 3, i32 3, i32 2, i32 1, i32 3, float 6\.400000e\+01'

CRAFTED = {
    # Signature elements.
    'hs_crafted_tess_rows': ('hs', TESS_FACTOR, '"SV_TessFactor", i8 9, i8 25, !14, i8 0, i32 16777216, '),
    'hs_crafted_tess_indices': ('hs', r'!14 = .*', '!14 = !{i32 0}'),
    'hs_crafted_patch_rows': ('hs', r'"TINT", i8 9, i8 0, !9, i8 0, i32 1, ', '"TINT", i8 9, i8 0, !9, i8 0, i32 1048576, '),
    'vs_crafted_no_rows': ('vs', COLOR_OUT, r'\1, i32 0, i8 4, i32 1, '),
    'vs_crafted_start_row': ('vs', COLOR_OUT, r'\1, i32 1, i8 4, i32 32, '),
    'ps_crafted_start_col': ('ps', TARGET, '"SV_Target", i8 9, i8 16, !9, i8 0, i32 1, i8 4, i32 0, i8 -2, '),
    'ps_crafted_half_indices': ('ps', TARGET, '"SV_Target", i8 9, i8 16, [1 x half] [half 1.0], i8 0, i32 1, i8 4, i32 0, i8 0, '),
    'ps_crafted_null_element': ('ps', r'!5 = .*', '!5 = !{null}'),
    # Stage state.
    'hs_crafted_points': ('hs', HULL_STATE, 'i32 -2147483647, i32 3, i32 2, i32 1, i32 3, float 6.400000e+01'),
    'hs_crafted_domain': ('hs', HULL_STATE, 'i32 3, i32 3, i32 4, i32 1, i32 3, float 6.400000e+01'),
    'hs_crafted_no_constants': ('hs', r'!19 = !\{void \(\)\* @constants, ', '!19 = !{null, '),
    'hs_crafted_no_state': ('hs', r'!6, null, !18\}', '!6, null, null}'),
    'vs_crafted_hull_state': ('vs', r'!3, null, null\}', '!3, null, !{i32 3, !{void ()* @main, i32 3, i32 3, i32 2, i32 1, i32 3, float 1.0}}}'),
    'gs_crafted_instances': ('gs', r'!8 = .*', '!8 = !{i32 3, i32 3, i32 1, i32 5, i32 33}'),
    'cs_crafted_group_size': ('cs', r'!9 = .*', '!9 = !{i32 65536, i32 65536, i32 1}'),
    'ps_crafted_no_body': ('ps', r'(?s)define void @main\(\) \{.*?\n\}', 'declare void @main()'),
}

here = pathlib.Path(__file__).parent
for name, (stage, old, new) in CRAFTED.items():
    source = 'cs_crafted_control' if stage == 'cs' else stage + '_crafted_usage_mask'
    text, edits = re.subn(old, new, (here / (source + '.ll')).read_text())
    if edits != 1:
        sys.exit(f'{name}: {edits} edits')
    with tempfile.NamedTemporaryFile('w', suffix='.ll') as ll:
        ll.write(text)
        ll.flush()
        subprocess.run([sys.argv[1], ll.name, here / (source + '.cso'), here / (name + '.cso')], check=True)
