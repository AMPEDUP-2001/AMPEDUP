"""Adapt the pinned MIT xbr renderer to desktop GLSL and Windows GL loading."""
import hashlib
from pathlib import Path
import re
import sys

source = Path(sys.argv[1]).read_bytes()
text = source.decode("utf8").replace("\r\n", "\n")
if hashlib.sha256(text.encode()).hexdigest() != "e07c38d9d7b9249574724ea9a0f9dfa21505e7ae383f5e41772f75d67d726f11":
    raise ValueError("Unexpected xbr.c, use xbootanim-quest 0e96760e35798344f6db2eeb677311c279154dae")

# Windows exports GL 1.1 functions, newer entry points come from the context.
base = set("""glBindTexture glBlendFunc glClear glClearColor glColorMask glCullFace
glDepthFunc glDepthMask glDisable glDrawArrays glDrawElements glEnable glFrontFace
glGenTextures glPixelStorei glPolygonOffset glReadBuffer glReadPixels glTexImage2D
glTexParameteri glViewport glClearDepth""".split())
text = text.replace("glClearDepthf(", "glClearDepth(")
text = re.sub(r'^#define SH_VER .*$', lambda _: '#define SH_VER "#version 430 core\\n"', text, flags=re.M)
# The mono player has no use for a second eye buffer.
text = text.replace("    make_color(SURF_SCREEN_R, scr_w, scr_h); make_depth_rb(SURF_SCREEN_R_DEPTH, scr_w, scr_h);", "")
names = sorted(set(re.findall(r"\bgl[A-Z]\w*(?=\()", text)) - base)
pre = ['#include <SDL_opengl.h>', '#include <SDL_opengl_glext.h>']
pre += [f'#define {n} boot_{n}' for n in names]
pre += [f'static PFN{n.upper()}PROC {n};' for n in names]
pre += ['static int load_boot_gl(void) {']
for n in names:
    pre.append(f'    {n} = (PFN{n.upper()}PROC)wglGetProcAddress("{n}");')
    pre.append(f'    if ((uintptr_t){n} <= 3 || (uintptr_t){n} == UINTPTR_MAX) return 0;')
pre += ['    return 1;', '}']
# All renderer allocations are released together, even on a shader error.
pre += ['static HANDLE pool;', '#define malloc(n) HeapAlloc(pool, 0, (n))',
        '#define aligned_alloc(a, n) HeapAlloc(pool, 0, (n))',
        '#define free(p) do { if (p) HeapFree(pool, 0, (p)); } while (0)']
text = text.replace('#include <GLES3/gl3.h>', '\n'.join(pre))
text += '\n#undef malloc\n#undef aligned_alloc\n#undef free\n'
Path(sys.argv[2]).write_text(text, encoding='utf8')
