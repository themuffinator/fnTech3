"""Motion correspondence must never exchange same-model entity histories."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from compiler_support import compiler_target_args

ROOT = Path(__file__).resolve().parents[1]


class RtxMotionIdentityTests(unittest.TestCase):
    def test_identity_ambiguity_reordering_and_teleports(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if compiler is None:
            self.skipTest('requires a C++ compiler')
        source = '''#include <cassert>
#include <cstdint>
#include <limits>
#include <cstdio>
typedef int qboolean;
typedef int qhandle_t;
typedef float vec3_t[3];
'''
        source += (ROOT / 'code/renderervk/rt/rt_motion.h').read_text()
        source += r'''
int main() {
    rtMotionEntity_t previous[2]={}, current[2]={};
    previous[0].model=previous[1].model=7;
    previous[0].count=previous[1].count=120;
    previous[0].topology=previous[1].topology=112;
    previous[0].materialGeneration=previous[1].materialGeneration=2;
    previous[0].identity=41;previous[1].identity=42;
    previous[1].origin[0]=4;
    // Two players exchange order and position: stable IDs keep their poses.
    current[0]=previous[1]; current[1]=previous[0];
    current[0].origin[0]=0; current[1].origin[0]=4;
    assert(RT_MotionMatch(current,2,0,previous,2,16)==1);
    assert(RT_MotionMatch(current,2,1,previous,2,16)==0);
    // No identity: neither submission order nor nearest distance proves
    // which of the identical parts it was. Both must discard history.
    current[0].identity=current[1].identity=previous[0].identity=previous[1].identity=-1;
    assert(RT_MotionMatch(current,2,0,previous,2,16)==-1);
    assert(RT_MotionMatch(current,2,1,previous,2,16)==-1);
    assert(RT_MotionMatch(current,1,0,previous,2,16)==-1);
    // A unique part is safe, but a disappearance, teleport, topology or
    // material-table change invalidates it even with equal vertex counts.
    assert(RT_MotionMatch(current,1,0,previous,1,16)==0);
    assert(RT_MotionMatch(current,1,0,previous,0,16)==-1);
    current[0].origin[0]=200;
    assert(RT_MotionMatch(current,1,0,previous,1,16)==-1);
    current[0]=previous[0];current[0].topology++;
    assert(RT_MotionMatch(current,1,0,previous,1,16)==-1);
    current[0]=previous[0];current[0].materialGeneration++;
    assert(RT_MotionMatch(current,1,0,previous,1,16)==-1);
    current[0]=previous[0];previous[0].taken=1;
    assert(RT_MotionMatch(current,1,0,previous,1,16)==-1);
    previous[0].taken=0;current[0].origin[0]=std::numeric_limits<float>::quiet_NaN();
    assert(RT_MotionMatch(current,1,0,previous,1,16)==-1);
    // Duplicate stable identities are ambiguous as well (same-model parts).
    current[0]=current[1]=previous[0];
    current[0].identity=current[1].identity=previous[0].identity=88;
    assert(RT_MotionMatch(current,2,0,previous,1,16)==-1);
    std::puts("identity, ambiguous parts, reordering, despawn and teleport: PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix='rtx-motion-') as temp:
            path = Path(temp)
            cpp = path / 'motion.cpp'
            exe = path / ('motion.exe' if os.name == 'nt' else 'motion')
            cpp.write_text(source, encoding='utf-8')
            subprocess.run([compiler, *compiler_target_args(compiler), '-std=c++17', str(cpp), '-o', str(exe)],
                           cwd=path, check=True, capture_output=True, text=True)
            result = subprocess.run([str(exe)], cwd=path, check=True, capture_output=True, text=True)
            self.assertIn('PASS', result.stdout)

    def test_motion_record_hash_and_single_pass_previous_positions(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if compiler is None:
            self.skipTest('requires a C++ compiler')
        backend = (ROOT / 'code/renderervk/rt/rt_backend.c').read_text(encoding='utf-8')

        def extract(sig):
            start = backend.index(sig)
            return backend[start:backend.index('\n}\n', start) + 3]

        source = r'''
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "code/qcommon/game_profile.h"
typedef int qboolean;
typedef int qhandle_t;
typedef float vec3_t[3];
typedef unsigned char byte;
typedef uint64_t VkDeviceSize;
typedef uint32_t VkBufferUsageFlags;
enum { qfalse = 0, qtrue = 1 };
#define Com_Memcpy memcpy
#define Com_Memset memset
#define VectorCopy(a,b) ((b)[0]=(a)[0], (b)[1]=(a)[1], (b)[2]=(a)[2])
#define MAX(a,b) ((a)>(b)?(a):(b))
#define RT_DYNAMIC_CLASSES 3
#define RT_LIGHT_MAX_COORD 65536.0f
#define VK_BUFFER_USAGE_STORAGE_BUFFER_BIT 1u
static float Com_Clamp(float lo, float hi, float v) { return v < lo ? lo : (v > hi ? hi : v); }
static qboolean RT_Vec3Valid(const vec3_t v, float limit) {
    for (int i = 0; i < 3; ++i) if (!std::isfinite(v[i]) || std::fabs(v[i]) > limit) return qfalse;
    return qtrue;
}
''' + (ROOT / 'code/renderervk/rt/rt_motion.h').read_text(encoding='utf-8') + r'''
struct vkRtPackedVertex_t {
    float xyz[4];
    float normal[4];
    float texCoord[2];
    uint32_t color;
    uint32_t materialIndex;
    float lightmapData[4];
};
struct vkRtCpuGeometry_t {
    vkRtPackedVertex_t *vertices;
    uint32_t *indices;
    uint32_t numVertices, numIndices;
};
struct trRefEntity_t {
    struct {
        qhandle_t hModel;
        vec3_t origin;
        struct { int entityNum; } rtcw, wolfet;
        struct { struct { int entityNumber; } pose; } mohaa;
        struct { int entityNumber; } alice;
    } e;
};
struct rtMotionFrame_t {
    rtMotionEntity_t *entities;
    uint32_t numEntities, entityCapacity;
    float *positions;
    uint32_t numPositions, positionCapacity;
};
struct rtMappedBuffer_t { void *mapped; VkDeviceSize size; };
struct rtFrame_t { rtMappedBuffer_t previous; };
static struct { comGameId_t gameId; } ri = { COM_GAME_MOHAA };
static uint32_t s_rtMaterialTables = 1;
static struct {
    vkRtCpuGeometry_t dynamic[RT_DYNAMIC_CLASSES];
    rtMotionFrame_t motion[2];
    qboolean hasPrevCamera;
    int64_t temporalTimeUs;
} s_rt;
static int failGrow = 0;
static qboolean RT_BvhGrow(void **array, uint32_t *capacity, uint32_t keep, uint32_t required, size_t elemSize) {
    if (failGrow) return qfalse;
    if (required <= *capacity) return qtrue;
    uint32_t cap = *capacity ? *capacity : 16u;
    while (cap < required) cap *= 2u;
    void *grown = malloc((size_t)cap * elemSize);
    if (!grown) return qfalse;
    if (*array && keep) memcpy(grown, *array, (size_t)keep * elemSize);
    free(*array);
    *array = grown;
    *capacity = cap;
    return qtrue;
}
static int64_t s_nowUs = 100000;
static int64_t vk_rt_now_microseconds(void) { return s_nowUs; }
static std::vector<float> s_mappedPrev;
static qboolean RT_EnsureMapped(rtMappedBuffer_t *buf, VkDeviceSize bytes, VkBufferUsageFlags, qboolean, qboolean, const char *) {
    s_mappedPrev.assign((size_t)(bytes / sizeof(float)), -999.0f);
    buf->mapped = s_mappedPrev.data();
    buf->size = bytes;
    return qtrue;
}
''' + extract('static void RT_MotionRecord( const trRefEntity_t *ent, int cls, uint32_t first, uint32_t firstIndex )') \
    + extract('static void RT_MotionRecordHashed(') \
    + extract('static qboolean RT_WritePreviousPositions( rtFrame_t *frame, const uint32_t vertexBase[RT_DYNAMIC_CLASSES],') + r'''
int main() {
    // 1. Topology hash sensitivity: every index (including tail), materialIndex and UV bit matters.
    std::vector<vkRtPackedVertex_t> verts(5);
    std::vector<uint32_t> idxs = {0, 1, 2, 2, 3, 4, 1};
    for (uint32_t i = 0; i < verts.size(); ++i) {
        memset(&verts[i], 0, sizeof(verts[i]));
        verts[i].xyz[0] = float(i + 1); verts[i].xyz[1] = float(i * 2); verts[i].xyz[2] = 3.0f;
        verts[i].materialIndex = i + 10;
        verts[i].texCoord[0] = 0.125f * float(i + 1);
        verts[i].texCoord[1] = 0.25f * float(i + 2);
    }
    s_rt.dynamic[0] = { verts.data(), idxs.data(), uint32_t(verts.size()), uint32_t(idxs.size()) };
    trRefEntity_t ent = {};
    ent.e.hModel = 4; ent.e.mohaa.pose.entityNumber = 12; ent.e.origin[0] = 10.0f;
    RT_MotionRecord(&ent, 0, 0, 0);
    assert(s_rt.motion[0].numEntities == 1);
    const uint64_t baseHash = s_rt.motion[0].entities[0].topology;
    // Cached and uncached geometry use only the selected profile's identity.
    ent.e.rtcw.entityNum = 21;
    ent.e.wolfet.entityNum = 22;
    auto checkIdentity = [&](comGameId_t profile, int expected) {
        ri.gameId = profile;
        s_rt.motion[0].numEntities = 0;
        RT_MotionRecord(&ent, 0, 0, 0);
        RT_MotionRecordHashed(&ent, 0, 0, uint32_t(verts.size()), baseHash);
        assert(s_rt.motion[0].numEntities == 2);
        for (int i : {0, 1}) {
            assert(s_rt.motion[0].entities[i].identity == expected);
            assert(s_rt.motion[0].entities[i].topology == baseHash);
        }
    };
    for (int number : {-1, 0, 23, 1021, 1022}) {
        ent.e.alice.entityNumber = number;
        for (auto profile : {COM_GAME_ALICE, COM_GAME_FAKK2})
            checkIdentity(profile, number >= 0 && number < 1022 ? number : -1);
    }
    ent.e.alice.entityNumber = 23;
    checkIdentity(COM_GAME_QUAKE3, -1);
    checkIdentity(COM_GAME_QUAKELIVE, -1);
    checkIdentity(COM_GAME_RTCW_SP, 21);
    checkIdentity(COM_GAME_RTCW_MP, 21);
    checkIdentity(COM_GAME_WOLFET, 22);
    checkIdentity(COM_GAME_MOHAA, 12);
    for (size_t i = 0; i < idxs.size(); ++i) {
        idxs[i] ^= 1u;
        s_rt.motion[0].numEntities = 0;
        RT_MotionRecord(&ent, 0, 0, 0);
        assert(s_rt.motion[0].entities[0].topology != baseHash);
        idxs[i] ^= 1u;
    }
    for (size_t i = 0; i < verts.size(); ++i) {
        verts[i].materialIndex ^= 1u;
        s_rt.motion[0].numEntities = 0;
        RT_MotionRecord(&ent, 0, 0, 0);
        assert(s_rt.motion[0].entities[0].topology != baseHash);
        verts[i].materialIndex ^= 1u;

        verts[i].texCoord[0] += 0.5f;
        s_rt.motion[0].numEntities = 0;
        RT_MotionRecord(&ent, 0, 0, 0);
        assert(s_rt.motion[0].entities[0].topology != baseHash);
        verts[i].texCoord[0] -= 0.5f;

        verts[i].texCoord[1] += 0.5f;
        s_rt.motion[0].numEntities = 0;
        RT_MotionRecord(&ent, 0, 0, 0);
        assert(s_rt.motion[0].entities[0].topology != baseHash);
        verts[i].texCoord[1] -= 0.5f;
    }

    // 2. Single-pass RT_WritePreviousPositions: gap + matched + unmatched + trailing test caster.
    std::vector<vkRtPackedVertex_t> c0(7), c2(4);
    for (uint32_t i = 0; i < c0.size(); ++i) {
        memset(&c0[i], 0, sizeof(c0[i]));
        c0[i].xyz[0] = 100.0f + i; c0[i].xyz[1] = 200.0f + i; c0[i].xyz[2] = 300.0f + i;
    }
    for (uint32_t i = 0; i < c2.size(); ++i) {
        memset(&c2[i], 0, sizeof(c2[i]));
        c2[i].xyz[0] = 500.0f + i; c2[i].xyz[1] = 600.0f + i; c2[i].xyz[2] = 700.0f + i;
    }
    std::vector<uint32_t> idxs0 = {0,1,2, 3,4,5};
    s_rt.dynamic[0] = { c0.data(), idxs0.data(), uint32_t(c0.size()), uint32_t(idxs0.size()) };
    s_rt.dynamic[1] = { nullptr, nullptr, 0, 0 };
    s_rt.dynamic[2] = { c2.data(), nullptr, uint32_t(c2.size()), 0 };
    s_rt.hasPrevCamera = qtrue;
    s_rt.temporalTimeUs = 84000;

    // Frame 1: gap [0..1), entity A [1..4), entity B [4..7) in class 0; trailing [0..4) in class 2.
    s_rt.motion[0].numEntities = 0;
    s_rt.motion[1].numEntities = 0;
    trRefEntity_t entA = {}, entB = {};
    entA.e.hModel = 1; entA.e.mohaa.pose.entityNumber = 1;
    entB.e.hModel = 2; entB.e.mohaa.pose.entityNumber = 2;
    s_rt.dynamic[0].numVertices = 4; s_rt.dynamic[0].numIndices = 3;
    RT_MotionRecord(&entA, 0, 1, 0);
    s_rt.dynamic[0].numVertices = 7; s_rt.dynamic[0].numIndices = 6;
    RT_MotionRecord(&entB, 0, 4, 3);
    rtFrame_t frame = {};
    const uint32_t vbase[3] = { 0, 7, 7 };
    assert(RT_WritePreviousPositions(&frame, vbase, 11));
    // Every vertex written with w=0 on first frame (no prior entities).
    for (uint32_t i = 0; i < 7; ++i) {
        assert(s_mappedPrev[i * 4 + 0] == 100.0f + i && s_mappedPrev[i * 4 + 3] == 0.0f);
    }
    for (uint32_t i = 0; i < 4; ++i) {
        assert(s_mappedPrev[(7 + i) * 4 + 0] == 500.0f + i && s_mappedPrev[(7 + i) * 4 + 3] == 0.0f);
    }

    // Frame 2: shift positions by +1.0; entA matches previous, entB teleports (unmatched).
    for (uint32_t i = 0; i < c0.size(); ++i) c0[i].xyz[0] += 1.0f;
    entB.e.origin[0] = 500.0f;
    s_rt.motion[0].numEntities = 0;
    s_rt.dynamic[0].numVertices = 4; s_rt.dynamic[0].numIndices = 3;
    RT_MotionRecord(&entA, 0, 1, 0);
    s_rt.dynamic[0].numVertices = 7; s_rt.dynamic[0].numIndices = 6;
    RT_MotionRecord(&entB, 0, 4, 3);
    assert(RT_WritePreviousPositions(&frame, vbase, 11));
    // Gap vertex 0: current pos, w=0.
    assert(s_mappedPrev[0] == 101.0f && s_mappedPrev[3] == 0.0f);
    // Matched entA vertices 1..3: frame-1 positions (101, 102, 103), w=1.
    for (uint32_t i = 1; i < 4; ++i) {
        assert(s_mappedPrev[i * 4 + 0] == 100.0f + i && s_mappedPrev[i * 4 + 3] == 1.0f);
    }
    // Unmatched entB vertices 4..6: current positions (105, 106, 107), w=0.
    for (uint32_t i = 4; i < 7; ++i) {
        assert(s_mappedPrev[i * 4 + 0] == 101.0f + i && s_mappedPrev[i * 4 + 3] == 0.0f);
    }
    // Trailing class-2 test caster vertices 7..10: current positions, w=0.
    for (uint32_t i = 0; i < 4; ++i) {
        assert(s_mappedPrev[(7 + i) * 4 + 0] == 500.0f + i && s_mappedPrev[(7 + i) * 4 + 3] == 0.0f);
    }
    free(s_rt.motion[0].entities); free(s_rt.motion[0].positions);
    free(s_rt.motion[1].entities); free(s_rt.motion[1].positions);
    std::puts("motion record hash and single-pass previous positions: PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix='rtx-motion-prev-') as temp:
            path = Path(temp)
            cpp = path / 'motion_prev.cpp'
            exe = path / ('motion_prev.exe' if os.name == 'nt' else 'motion_prev')
            cpp.write_text(source, encoding='utf-8')
            built = subprocess.run([compiler, *compiler_target_args(compiler), '-std=c++17', '-I', str(ROOT), str(cpp), '-o', str(exe)],
                                   cwd=path, capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run([str(exe)], cwd=path, check=True, capture_output=True, text=True)
            self.assertIn('PASS', result.stdout)

    def test_dirty_descriptors_and_stack_buffered_uploads_in_backend(self) -> None:
        backend = (ROOT / 'code/renderervk/rt/rt_backend.c').read_text(encoding='utf-8').replace('\r\n', '\n')
        def extract(sig: str) -> str:
            start = backend.index(sig)
            brace = backend.index('\n{\n', start)
            end = backend.index('\n}\n', brace) + 3
            return backend[start:end]
        # Uniforms and lights build on stack before publishing to mapped GPU memory.
        uniforms = extract('static void RT_WriteFrameUniforms(')
        self.assertIn('rtFrameUniforms_t localU;', uniforms)
        self.assertIn('rtFrameUniforms_t *u = &localU;', uniforms)
        self.assertIn('Com_Memcpy( frame->frame.mapped, &localU, sizeof( localU ) );', uniforms)
        lights = extract('static qboolean RT_UploadLights( rtFrame_t *frame )')
        self.assertEqual(lights.count('rtGpuLight_t localLight;'), 2)
        self.assertIn('dst[ staticCount + count ] = localLight;', lights)
        self.assertIn('dst[ staticCount + count + materials ] = localLight;', lights)
        self.assertIn('frame->animatedValid = qtrue;', lights)
        # Descriptor updates dirty-track per-frame bindings and guard against handle reuse.
        desc = extract('static void RT_UpdateDescriptors( rtFrame_t *frame, uint32_t compositeSlot )')
        self.assertIn('frame->descResourceGen != s_rt.resourceGeneration', desc)
        self.assertIn('frame->descColorAttachmentGen != s_vkColorAttachmentChanges', desc)
        self.assertIn('if ( writeCount > 0 ) {\n\t\tqvkUpdateDescriptorSets(', desc)
        self.assertIn('s_rt.sceneColorSampler = vk_find_sampler( &samplerDef );', desc)
        # Cached entities use the single-pass fused transform+stamp+remap path.
        fused = extract('static qboolean RT_AppendCachedEntityFused(')
        self.assertIn('const vkRtPackedVertex_t *sv = &srcVerts[v];', fused)
        self.assertIn('vkRtPackedVertex_t *dv = &dstVerts[v];', fused)
        self.assertIn('cacheEntry->topologyHash', fused)
        self.assertIn('cacheEntry->topologyMaterialGen == s_rtMaterialTables', fused)


if __name__ == '__main__':
    unittest.main()
