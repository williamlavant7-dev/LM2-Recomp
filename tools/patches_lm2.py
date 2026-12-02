"""Per-instruction replacements for Luigi's Mansion 2 HD, applied by gen.py (guest address -> function(gen, addr)
returning C code), like tools/patches.py is for Link's Awakening.

Wide screens: every 3D camera's projection is built by one function (0x844078: projection, fovy, aspect, near, far ->
m00 = cot(fovy/2) / aspect, m11 = cot(fovy/2)), which takes the aspect into s20 with `vmov s20, s1`. The aspect comes
from the cameras' own data (16:9 in the camera constructors and in the camera animations of the cutscenes), so it is
replaced at the one place they all go through: rt_lm2_aspect() (runtime/nvn/output_scale.c) widens a 16:9 aspect by
the picture's shape when it fills a wider window (Aspect ratio: Unlocked); any other aspect (a camera drawing into a
texture of its own shape) stays as it is.
"""
import struct
from game_addresses import ADDRESS as A

PROJECTION_ASPECT = A.ASPECT_SITES_0


def _projection_aspect(gen, a):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xeeb0aa60, hex(w)  # vmov.f32 s20, s1
    return ('{ extern float rt_lm2_aspect(float); S_(20) = rt_lm2_aspect(S_(1)); }'
            f'  /* {a:#x}: vmov s20, s1 (projection aspect) */')


PATCHES = {PROJECTION_ASPECT: _projection_aspect}
HOOKS = {}
