"""GLx `nextBundle` static VBO second-bundle texture coordinate preservation.

Ritual and Medal of Honor world shaders (656 `$lightmap` and 90 dual-texture
`nextBundle` stages in MOHAA, including `textures/mohtest/flrwood1_rep`,
`textures/mohtest/flrwood2`, and `textures/mohtest/platestonedrktn` in
`DM/mohdm1`, plus 58 in F.A.K.K.2) populate `bundle[1]`, `mtEnv = GL_MODULATE`,
and `tessFlags |= TESS_ST1` during `ParseStage()` via `R_AliceEndStage()`.

GLx's `FinishShader()` previously overwrote `stages[i].tessFlags = TESS_ST0`
before `CollapseMultitexture()`. Because `nextBundle` stages do not run through
`CollapseMultitexture()`, `TESS_ST1` stayed cleared: `tr_vbo.c` omitted bundle 1
from `svarsSize`, left `tex_offset[1]` at 0, skipped `R_ComputeTexCoords(1, ...)`,
and bound byte 0 of the world VBO as lightmap coordinates at draw time, turning
affected static world surfaces solid black on GLx while Vulkan drew them
normally.
"""
from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

from compiler_support import compiler_target_args


ROOT = pathlib.Path(__file__).resolve().parents[1]
GL_SHADER_C = ROOT / "code" / "renderer" / "tr_shader.c"
VK_SHADER_C = ROOT / "code" / "renderervk" / "tr_shader.c"
GL_VBO_C = ROOT / "code" / "renderer" / "tr_vbo.c"
ALICE_SHADER_H = ROOT / "code" / "renderercommon" / "tr_alice_shader.h"


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for idx in range(brace, len(source)):
        ch = source[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : idx + 1]
    raise AssertionError(f"Unclosed function for {signature}")


class GlxNextBundleVboTests(unittest.TestCase):
    def test_glx_finish_shader_preserves_tess_st1_for_nextbundle(self) -> None:
        gl_shader = GL_SHADER_C.read_text(encoding="utf-8")
        finish = extract_function(gl_shader, "static shader_t *FinishShader( void )")
        m = re.search(
            r"for\s*\(\s*i\s*=\s*0;\s*i\s*<\s*stage;\s*i\+\+\s*\)\s*\{([^}]*)\}",
            finish,
        )
        self.assertIsNotNone(m, "FinishShader tessFlags initialization loop not found")
        loop_body = m.group(1)
        self.assertIn("TESS_ST0", loop_body)
        self.assertIn("stages[i].mtEnv", loop_body)
        self.assertIn("TESS_ST1", loop_body)
        # Ensure we no longer blindly clobber tessFlags to TESS_ST0 alone.
        self.assertNotRegex(loop_body, r"stages\[i\]\.tessFlags\s*=\s*TESS_ST0\s*;")

        # Confirm tr_vbo.c gates static VBO ST1 allocation, offset assignment,
        # and texcoord upload on TESS_ST1 before RB_IterateStagesVBO binds it.
        gl_vbo = GL_VBO_C.read_text(encoding="utf-8")
        self.assertIn("if ( stage->tessFlags & TESS_ST1 )", gl_vbo)
        self.assertIn("if ( pStage->tessFlags & TESS_ST1 )", gl_vbo)
        self.assertIn("R_ComputeTexCoords( 1, &pStage->bundle[1] );", gl_vbo)
        self.assertIn("pStage->tex_offset[1]", gl_vbo)

    def test_vertex_collapse_and_whiteimage_simplification_guard_nextbundle(self) -> None:
        for path in (GL_SHADER_C, VK_SHADER_C):
            with self.subTest(path=str(path.relative_to(ROOT))):
                src = path.read_text(encoding="utf-8")
                collapse = extract_function(src, "static void VertexLightingCollapse( void )")
                self.assertIn("stages[0].mtEnv = 0;", collapse)
                self.assertIn("Com_Memset( &stages[0].bundle[1], 0, sizeof( stages[0].bundle[1] ) );", collapse)
                self.assertIn("shader.multitextureEnv = qfalse;", collapse)

                finish = extract_function(src, "static shader_t *FinishShader( void )")
                white_start = finish.index('// whiteimage + "filter" texture == texture')
                rtcw_start = finish.index("/* RTCW asks for a diffuse-lit copy", white_start)
                white_block = finish[white_start:rtcw_start]
                self.assertIn("!stages[0].mtEnv", white_block)
                self.assertIn("!stages[1].mtEnv", white_block)

    def test_compiled_finish_shader_tessflags_and_vbo_st1_layout(self) -> None:
        compiler = shutil.which("clang") or shutil.which("gcc")
        if not compiler:
            self.skipTest("No C compiler (clang/gcc) available")

        gl_shader = GL_SHADER_C.read_text(encoding="utf-8")
        finish = extract_function(gl_shader, "static shader_t *FinishShader( void )")
        m = re.search(
            r"for\s*\(\s*i\s*=\s*0;\s*i\s*<\s*stage;\s*i\+\+\s*\)\s*\{[^}]*\}",
            finish,
        )
        self.assertIsNotNone(m)
        prod_loop = m.group(0)

        collapse_fn = extract_function(gl_shader, "static void VertexLightingCollapse( void )")
        mt_clear_match = re.search(
            r"if\s*\(\s*stages\[0\]\.mtEnv\s*\)\s*\{[^}]*\}",
            collapse_fn,
        )
        self.assertIsNotNone(mt_clear_match)
        prod_collapse_clear = mt_clear_match.group(0)

        harness = f"""
#include <assert.h>
#include <stdint.h>
#include <string.h>

typedef int qboolean;
#define qtrue 1
#define qfalse 0
#define Com_Memset memset

#define TESS_ST0 (1u << 0)
#define TESS_ST1 (1u << 1)
#define GL_MODULATE 0x2100

typedef struct {{
    void *image[1];
    int lightmap;
}} textureBundle_t;

typedef struct {{
    qboolean active;
    int mtEnv;
    uint32_t tessFlags;
    textureBundle_t bundle[2];
    uint32_t color_offset;
    uint32_t tex_offset[2];
}} shaderStage_t;

typedef struct {{
    qboolean multitextureEnv;
}} shader_t;

static shader_t shader;
static shaderStage_t stages[4];

static void run_finish_tessflags(int stage) {{
    int i;
    {prod_loop}
}}

static void run_collapse_mt_clear(void) {{
    {prod_collapse_clear}
}}

static void compute_vbo_stage_layout(shaderStage_t *pStage, uint32_t numVertexes,
                                     uint32_t baseOffs, uint32_t *outSvarsSize) {{
    uint32_t svarsSize = 4; /* color4ub_t */
    if (pStage->tessFlags & TESS_ST0) svarsSize += 8; /* vec2_t */
    if (pStage->tessFlags & TESS_ST1) svarsSize += 8; /* vec2_t */
    *outSvarsSize = svarsSize;

    uint32_t offs = baseOffs;
    pStage->color_offset = offs; offs += numVertexes * 4;
    if (pStage->tessFlags & TESS_ST0) {{
        pStage->tex_offset[0] = offs; offs += numVertexes * 8;
    }}
    if (pStage->tessFlags & TESS_ST1) {{
        pStage->tex_offset[1] = offs; offs += numVertexes * 8;
    }}
}}

int main(void) {{
    /* 1. MOHAA nextBundle world shader (e.g. textures/mohtest/flrwood1_rep):
     *    R_AliceEndStage sets mtEnv = GL_MODULATE and tessFlags |= TESS_ST1. */
    memset(&shader, 0, sizeof(shader));
    memset(stages, 0, sizeof(stages));
    shader.multitextureEnv = qtrue;
    stages[0].active = qtrue;
    stages[0].mtEnv = GL_MODULATE;
    stages[0].tessFlags = TESS_ST1;
    stages[0].bundle[0].image[0] = (void *)0x1;
    stages[0].bundle[1].image[0] = (void *)0x2;
    stages[0].bundle[1].lightmap = 3;

    run_finish_tessflags(1);
    assert(stages[0].tessFlags == (TESS_ST0 | TESS_ST1));

    uint32_t svars = 0;
    compute_vbo_stage_layout(&stages[0], 64, 4096, &svars);
    assert(svars == 4 + 8 + 8);
    assert(stages[0].color_offset == 4096);
    assert(stages[0].tex_offset[0] == 4096 + 64 * 4);
    assert(stages[0].tex_offset[1] == 4096 + 64 * 4 + 64 * 8);
    assert(stages[0].tex_offset[1] != 0);

    /* 2. Plain single-bundle shader (Q3/QL/RTCW/etc.): mtEnv == 0 keeps only TESS_ST0. */
    memset(&shader, 0, sizeof(shader));
    memset(stages, 0, sizeof(stages));
    stages[0].active = qtrue;
    stages[0].mtEnv = 0;
    stages[0].bundle[0].image[0] = (void *)0x1;
    run_finish_tessflags(1);
    assert(stages[0].tessFlags == TESS_ST0);
    compute_vbo_stage_layout(&stages[0], 64, 4096, &svars);
    assert(svars == 4 + 8);
    assert(stages[0].tex_offset[1] == 0);

    /* 3. Multi-stage shader with nextBundle on stage 0 after VertexLightingCollapse:
     *    clearing mtEnv/bundle[1] leaves only TESS_ST0. */
    memset(&shader, 0, sizeof(shader));
    memset(stages, 0, sizeof(stages));
    shader.multitextureEnv = qtrue;
    stages[0].active = qtrue;
    stages[0].mtEnv = GL_MODULATE;
    stages[0].bundle[0].image[0] = (void *)0x1;
    stages[0].bundle[1].image[0] = (void *)0x2;
    stages[0].bundle[1].lightmap = 5;
    run_collapse_mt_clear();
    assert(stages[0].mtEnv == 0);
    assert(stages[0].bundle[1].image[0] == NULL);
    assert(stages[0].bundle[1].lightmap == 0);
    assert(shader.multitextureEnv == qfalse);
    run_finish_tessflags(1);
    assert(stages[0].tessFlags == TESS_ST0);

    return 0;
}}
"""
        with tempfile.TemporaryDirectory(prefix="glx-nb-vbo-") as tmp:
            src_path = pathlib.Path(tmp) / "test.c"
            exe_path = pathlib.Path(tmp) / "test.exe"
            src_path.write_text(harness, encoding="utf-8")
            cmd = [compiler, *compiler_target_args(compiler), str(src_path), "-o", str(exe_path)]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            run = subprocess.run([str(exe_path)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
