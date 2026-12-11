"""Medal of Honor: fence-mask BSP translation, decoders (.fcm/.ftx/.tga),
and ST sampler tests (happy path and adversarial/malformed inputs)."""
from pathlib import Path
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
import zipfile

from compiler_support import compiler_target_args

ROOT = Path(__file__).resolve().parents[1]
RETAIL_PAK_DIR = Path(r'E:\Games\Medal of Honor Allied Assault\main')


class MohaaFenceMaskTests(unittest.TestCase):
    def _compile_and_run(self, c_source, extra_args=()):
        compiler = shutil.which('clang') or shutil.which('gcc')
        if not compiler:
            self.skipTest('C compiler required')
        target = compiler_target_args(compiler)
        if os.name == 'nt' and not target:
            target = ['-DFNTECH3_Q3_ONLY']
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            src = folder / 'test_fence.c'
            exe = folder / 'test_fence.exe'
            src.write_text(c_source, encoding='utf-8')
            cmd = [
                compiler, *target, '-DCM_MOHAA_FENCE_STANDALONE',
                '-D_CRT_SECURE_NO_WARNINGS', '-I', str(ROOT / 'code/qcommon'),
                str(src), str(ROOT / 'code/qcommon/cm_mohaa_fence.c'),
                *extra_args, '-o', str(exe),
            ]
            built = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            return ran.stdout

    def test_decoders_sampler_and_malformed_inputs(self):
        harness = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "q_shared.h"
#include "cm_mohaa_fence.h"

int16_t ShortSwap(int16_t l) { return (int16_t)(((uint16_t)l >> 8) | ((uint16_t)l << 8)); }
int32_t LongSwap(int32_t l) {
    uint32_t u = (uint32_t)l;
    return (int32_t)((u >> 24) | ((u >> 8) & 0xff00u) | ((u << 8) & 0xff0000u) | (u << 24));
}
float FloatSwap(const float *f) { return *f; }
void Q_strncpyz(char *dest, const char *src, int destsize) {
    if (!dest || destsize < 1) return;
    strncpy(dest, src ? src : "", (size_t)(destsize - 1));
    dest[destsize - 1] = '\0';
}

static int allocCount = 0;
static void *TestAlloc(int bytes) {
    allocCount++;
    return malloc((size_t)bytes);
}

static void WriteLE16(byte *p, uint16_t v) { p[0] = (byte)(v & 0xff); p[1] = (byte)(v >> 8); }
static void WriteLE32(byte *p, uint32_t v) {
    p[0] = (byte)(v & 0xff); p[1] = (byte)((v >> 8) & 0xff);
    p[2] = (byte)((v >> 16) & 0xff); p[3] = (byte)((v >> 24) & 0xff);
}

int main(void) {
    /* 1. Uncompressed 32-bit bottom-up 2x2 TGA:
     *    file row 0 (bottom -> dstRow 1): (0,1)=alpha 0,   (1,1)=alpha 255
     *    file row 1 (top    -> dstRow 0): (0,0)=alpha 200, (1,0)=alpha 50
     *    Expected bit layout (index = x + y*2):
     *      bit 0 (0,0)=1, bit 1 (1,0)=0, bit 2 (0,1)=0, bit 3 (1,1)=1 => 0x09. */
    byte tga[18 + 4 * 4];
    memset(tga, 0, sizeof(tga));
    tga[2] = 2; /* uncompressed true-color */
    WriteLE16(tga + 12, 2);
    WriteLE16(tga + 14, 2);
    tga[16] = 32;
    tga[17] = 0; /* bottom-up */
    tga[18 + 0 * 4 + 3] = 0;
    tga[18 + 1 * 4 + 3] = 255;
    tga[18 + 2 * 4 + 3] = 200;
    tga[18 + 3 * 4 + 3] = 50;

    int w = 0, h = 0;
    byte *bits = NULL;
    qboolean allOpaque = qfalse, allTrans = qfalse;
    allocCount = 0;
    assert(CM_MOHAA_DecodeFenceMaskTGA(tga, (int)sizeof(tga), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(w == 2 && h == 2 && bits != NULL && !allOpaque && !allTrans && allocCount == 1);
    assert(bits[0] == 0x09);

    /* Sample all four quadrants and wrapped / negative-epsilon ST coords. */
    cmMOHAAFenceMask_t mask;
    memset(&mask, 0, sizeof(mask));
    mask.width = 2; mask.height = 2; mask.data = bits;
    dsideEquationMOHAA_t eq;
    memset(&eq, 0, sizeof(eq));
    eq.fSeq[0] = 1.0f; /* s = x */
    eq.fTeq[1] = 1.0f; /* t = y */

    vec3_t p00 = { 0.25f, 0.25f, 0.0f };
    vec3_t p10 = { 0.75f, 0.25f, 0.0f };
    vec3_t p01 = { 0.25f, 0.75f, 0.0f };
    vec3_t p11 = { 0.75f, 0.75f, 0.0f };
    vec3_t pWrap = { -0.25f, 1.75f, 0.0f }; /* wraps to (0.75, 0.75) -> solid */
    vec3_t pNegEps = { -1e-9f, -1e-9f, 0.0f }; /* floor edge must clamp cleanly */
    vec3_t pNaN = { 0.0f, 0.0f, 0.0f };
    pNaN[0] = (float)NAN;

    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, p00) == qtrue);
    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, p10) == qfalse);
    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, p01) == qfalse);
    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, p11) == qtrue);
    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, pWrap) == qtrue);
    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, pNegEps) == qtrue);
    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, pNaN) == qtrue);
    assert(CM_MOHAA_SampleFenceMask(NULL, &eq, p10) == qtrue);
    assert(CM_MOHAA_SampleFenceMask(&mask, NULL, p10) == qtrue);
    mask.alwaysPass = qtrue;
    assert(CM_MOHAA_SampleFenceMask(&mask, &eq, p00) == qfalse);
    free(bits);

    /* 2. Top-down 32-bit TGA flips vertically relative to bottom-up. */
    tga[17] = 0x20;
    bits = NULL;
    assert(CM_MOHAA_DecodeFenceMaskTGA(tga, (int)sizeof(tga), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(bits != NULL && bits[0] == 0x06); /* (0,0)=0, (1,0)=1, (0,1)=1, (1,1)=0 */
    free(bits);

    /* 3. RLE 32-bit TGA (type 10): 2-pixel opaque run + 2 raw transparent pixels (top-down). */
    byte rle[18 + 1 + 4 + 1 + 8];
    memset(rle, 0, sizeof(rle));
    rle[2] = 10;
    WriteLE16(rle + 12, 2);
    WriteLE16(rle + 14, 2);
    rle[16] = 32;
    rle[17] = 0x20;
    rle[18] = 0x81; /* RLE count 2 */
    rle[22] = 255;  /* alpha = 255 */
    rle[23] = 0x01; /* raw count 2 */
    rle[27] = 0;
    rle[31] = 127;  /* < 128 -> transparent */
    bits = NULL;
    assert(CM_MOHAA_DecodeFenceMaskTGA(rle, (int)sizeof(rle), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(bits != NULL && bits[0] == 0x03 && !allOpaque && !allTrans);
    free(bits);

    /* 4. Malformed / truncated RLE & non-32-bit TGAs must fail cleanly with zero allocations. */
    allocCount = 0;
    assert(!CM_MOHAA_DecodeFenceMaskTGA(rle, (int)sizeof(rle) - 2, TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(allocCount == 0);
    tga[16] = 24;
    assert(!CM_MOHAA_DecodeFenceMaskTGA(tga, (int)sizeof(tga), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(allocCount == 0);
    tga[16] = 32;
    assert(!CM_MOHAA_DecodeFenceMaskTGA(tga, 10, TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    WriteLE16(tga + 12, 0);
    assert(!CM_MOHAA_DecodeFenceMaskTGA(tga, (int)sizeof(tga), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));

    /* 5. All-opaque & all-transparent uncompressed TGAs allocate nothing. */
    WriteLE16(tga + 12, 2);
    tga[18 + 3] = tga[18 + 7] = tga[18 + 11] = tga[18 + 15] = 255;
    allocCount = 0; bits = NULL;
    assert(CM_MOHAA_DecodeFenceMaskTGA(tga, (int)sizeof(tga), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(allOpaque && !allTrans && bits == NULL && allocCount == 0);
    tga[18 + 3] = tga[18 + 7] = tga[18 + 11] = tga[18 + 15] = 0;
    assert(CM_MOHAA_DecodeFenceMaskTGA(tga, (int)sizeof(tga), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(!allOpaque && allTrans && bits == NULL && allocCount == 0);

    /* 6. FCM decoder validation (good, bad version, size mismatch). */
    byte fcm[13];
    WriteLE32(fcm + 0, MOHAA_FENCEMASK_VERSION);
    WriteLE32(fcm + 4, 2);
    WriteLE32(fcm + 8, 2);
    fcm[12] = 0x05;
    const byte *fcmBits = NULL;
    int bitBytes = 0;
    assert(CM_MOHAA_DecodeFenceMaskFCM(fcm, (int)sizeof(fcm), &w, &h, &fcmBits, &bitBytes));
    assert(w == 2 && h == 2 && bitBytes == 1 && fcmBits[0] == 0x05);
    assert(!CM_MOHAA_DecodeFenceMaskFCM(fcm, 12, &w, &h, &fcmBits, &bitBytes));
    WriteLE32(fcm + 0, 99);
    assert(!CM_MOHAA_DecodeFenceMaskFCM(fcm, (int)sizeof(fcm), &w, &h, &fcmBits, &bitBytes));

    /* 7. FTX decoder validation. */
    byte ftx[12 + 4 * 2];
    WriteLE32(ftx + 0, 2);
    WriteLE32(ftx + 4, 1);
    WriteLE32(ftx + 8, 1);
    memset(ftx + 12, 0, 8);
    ftx[12 + 3] = 200;
    ftx[12 + 7] = 10;
    bits = NULL;
    assert(CM_MOHAA_DecodeFenceMaskFTX(ftx, (int)sizeof(ftx), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));
    assert(w == 2 && h == 1 && bits != NULL && bits[0] == 0x01);
    free(bits);
    WriteLE32(ftx + 8, 0); /* no alpha -> solid fallback */
    assert(!CM_MOHAA_DecodeFenceMaskFTX(ftx, (int)sizeof(ftx), TestAlloc, &w, &h, &bits, &allOpaque, &allTrans));

    /* 8. BSP v19 translation preserves shaderFenceMasks and forces NUL termination. */
    dheaderMOHAA_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.ident = MOHAA_BSP_IDENT;
    hdr.version = MOHAA_BSP_VERSION;
    hdr.lumps[LUMP_MOHAA_SHADERS].fileofs = (int32_t)sizeof(hdr);
    hdr.lumps[LUMP_MOHAA_SHADERS].filelen = (int32_t)(2 * sizeof(dshaderMOHAA_t));
    byte bsp[sizeof(hdr) + 2 * sizeof(dshaderMOHAA_t)];
    memset(bsp, 0, sizeof(bsp));
    memcpy(bsp, &hdr, sizeof(hdr));
    dshaderMOHAA_t *sh = (dshaderMOHAA_t *)(bsp + sizeof(hdr));
    strcpy(sh[0].shader, "textures/test/fence");
    sh[0].contentFlags = MOHAA_CONTENTS_FENCE;
    strcpy(sh[0].fenceMaskImage, "textures/test/fence.tga");
    strcpy(sh[1].shader, "textures/common/nodraw");
    memset(sh[1].fenceMaskImage, 'x', MAX_QPATH); /* unterminated 64-byte string */
    mohaa_translation_t tr;
    char err[128];
    assert(MOHAA_TranslateToV46(bsp, (int)sizeof(bsp), TestAlloc, free, &tr, err, sizeof(err)));
    assert(tr.numShaders == 2 && tr.shaderFenceMasks != NULL);
    assert(strcmp(tr.shaderFenceMasks, "textures/test/fence.tga") == 0);
    assert(tr.shaderFenceMasks[MAX_QPATH + MAX_QPATH - 1] == '\0');
    free(tr.data);

    puts("MOHAA fence mask unit tests passed");
    return 0;
}
'''
        out = self._compile_and_run(harness)
        self.assertIn('MOHAA fence mask unit tests passed', out)

    def test_retail_fence_masks_decode_cleanly(self):
        if not (RETAIL_PAK_DIR / 'Pak0.pk3').is_file():
            self.skipTest('Retail MOHAA installation not present')
        compiler = shutil.which('clang') or shutil.which('gcc')
        if not compiler:
            self.skipTest('C compiler required')
        paks = [zipfile.ZipFile(p) for p in sorted(RETAIL_PAK_DIR.glob('Pak*.pk3'))]
        try:
            index = {}
            for z in paks:
                for n in z.namelist():
                    index[n.lower()] = (z, n)
            masks = set()
            for key, (z, n) in index.items():
                if key.startswith('maps/') and key.endswith('.bsp'):
                    d = z.read(n)
                    ofs, ln = struct.unpack_from('<ii', d, 12)
                    for i in range(0, ln, 140):
                        cf = struct.unpack_from('<i', d, ofs + i + 68)[0]
                        if cf & 0x2000:
                            m = d[ofs + i + 76:ofs + i + 140].split(b'\x00', 1)[0].decode('latin1')
                            if m and m.lower() not in ('ignore', 'nomask'):
                                masks.add(m.lower().replace('\\', '/'))
            with tempfile.TemporaryDirectory() as directory:
                folder = Path(directory)
                tga_dir = folder / 'tgas'
                tga_dir.mkdir()
                expected_32bit = 0
                for idx, m in enumerate(sorted(masks)):
                    z, n = index[m]
                    raw = z.read(n)
                    if len(raw) >= 18 and raw[16] == 32:
                        expected_32bit += 1
                    (tga_dir / f'{idx:03d}.tga').write_bytes(raw)
                harness = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "q_shared.h"
#include "cm_mohaa_fence.h"
int16_t ShortSwap(int16_t l) { return l; }
int32_t LongSwap(int32_t l) { return l; }
float FloatSwap(const float *f) { return *f; }
void Q_strncpyz(char *d, const char *s, int n) { strncpy(d, s ? s : "", (size_t)(n - 1)); d[n - 1] = 0; }
static void *TestAlloc(int n) { return malloc((size_t)n); }
int main(int argc, char **argv) {
    int ok32 = 0, mixed = 0;
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        assert(f != NULL);
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        byte *buf = (byte *)malloc((size_t)sz);
        assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
        fclose(f);
        int w = 0, h = 0;
        byte *bits = NULL;
        qboolean ao = qfalse, at = qfalse;
        if (CM_MOHAA_DecodeFenceMaskTGA(buf, (int)sz, TestAlloc, &w, &h, &bits, &ao, &at)) {
            ok32++;
            if (bits) { mixed++; free(bits); }
        }
        free(buf);
    }
    printf("decoded=%d mixed=%d\n", ok32, mixed);
    return 0;
}
'''
                target = compiler_target_args(compiler)
                if os.name == 'nt' and not target:
                    target = ['-DFNTECH3_Q3_ONLY']
                src = folder / 'retail_probe.c'
                exe = folder / 'retail_probe.exe'
                src.write_text(harness, encoding='utf-8')
                built = subprocess.run([
                    compiler, *target, '-DCM_MOHAA_FENCE_STANDALONE',
                    '-D_CRT_SECURE_NO_WARNINGS', '-I', str(ROOT / 'code/qcommon'),
                    str(src), str(ROOT / 'code/qcommon/cm_mohaa_fence.c'), '-o', str(exe)
                ], cwd=ROOT, capture_output=True, text=True, timeout=60)
                self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                files = [str(p) for p in sorted(tga_dir.glob('*.tga'))]
                ran = subprocess.run([str(exe), *files], cwd=ROOT, capture_output=True, text=True, timeout=30)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertIn(f'decoded={expected_32bit}', ran.stdout)
                self.assertGreater(expected_32bit, 80)
        finally:
            for z in paks:
                z.close()


if __name__ == '__main__':
    unittest.main()
