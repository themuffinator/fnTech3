"""Execute the production BVH builder/refitter on moving and invalid geometry."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from compiler_support import compiler_target_args

ROOT = Path(__file__).resolve().parents[1]


class RtxBvhRefitTests(unittest.TestCase):
    def test_refit_updates_all_leaf_and_parent_bounds(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if compiler is None:
            self.skipTest('requires a C++ compiler')
        source = r'''
#include <cassert>
#include <cmath>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <limits>
#include <vector>
#define ID_INLINE inline
#define MIN(a,b) ((a)<(b)?(a):(b))
#define MAX(a,b) ((a)>(b)?(a):(b))
#define ARRAY_LEN(a) (sizeof(a)/sizeof((a)[0]))
#define VectorCopy(a,b) std::memcpy((b),(a),3*sizeof(float))
#define Com_Memcpy std::memcpy
#define Com_Memset std::memset
#define RT_HostAlloc std::malloc
#define RT_HostFree std::free
#define PRINT_WARNING 1
typedef bool qboolean;
const bool qtrue=true, qfalse=false;
static void print_stub(int,const char*,...) {}
struct { void (*Printf)(int,const char*,...); } ri = { print_stub };
struct vkRtPackedVertex_t { float xyz[4]; float normal[4]; uint32_t materialIndex; };
static uint32_t RT_MaterialFlags(uint32_t) { return 0; }
''' + '#include "' + (ROOT / 'code/renderervk/rt/rt_gpu.h').as_posix() + '"\n' + (
            ROOT / 'code/renderervk/rt/rt_bvh.c').read_text() + r'''
static void validate(const rtBvh_t& bvh, const std::vector<vkRtPackedVertex_t>& verts,
                     const std::vector<uint32_t>& indices, uint32_t bias) {
    for (uint32_t i=0; i<bvh.numNodes; ++i) {
        const auto& n=bvh.nodes[i];
        if (!n.count) {
            for (uint32_t c=n.first; c<=n.first+1; ++c)
                for (int k=0; k<3; ++k) {
                    assert(n.bmin[k]<=bvh.nodes[c].bmin[k]);
                    assert(n.bmax[k]>=bvh.nodes[c].bmax[k]);
                }
        } else {
            for (uint32_t j=n.first; j<n.first+n.count; ++j) {
                const auto& t=bvh.tris[j]; uint32_t id;
                memcpy(&id,&t.v0[3],sizeof(id)); assert(id>=bias); id-=bias;
                float p1[3] = { t.v0[0] + t.v1[0], t.v0[1] + t.v1[1], t.v0[2] + t.v1[2] };
                float p2[3] = { t.v0[0] + t.v2[0], t.v0[1] + t.v2[1], t.v0[2] + t.v2[2] };
                const float* corners[3]={t.v0,p1,p2};
                for (int c=0;c<3;++c) for(int k=0;k<3;++k) {
                    assert(std::fabs(corners[c][k]-verts[indices[id*3+c]].xyz[k]) < 1e-4f);
                    assert(verts[indices[id*3+c]].xyz[k]>=n.bmin[k] && verts[indices[id*3+c]].xyz[k]<=n.bmax[k]);
                }
            }
        }
    }
}
int main() {
    std::vector<vkRtPackedVertex_t> vertices(96*3);
    std::vector<uint32_t> indices(vertices.size());
    for (unsigned t=0;t<96;++t) for(unsigned c=0;c<3;++c) {
        auto& v=vertices[t*3+c]; indices[t*3+c]=t*3+c;
        v.xyz[0]=float(t*4+(c==1)); v.xyz[1]=float(c==2); v.xyz[2]=float(t%3);
    }
    rtBvh_t bvh={}; uint32_t no,to;
    assert(RT_BvhAppend(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),96,17,qtrue,&no,&to));
    assert(no==0 && to==0 && bvh.numNodes>1);
    const float cost=RT_BvhCost(&bvh);
    std::vector<rtBvhNode_t> topology(bvh.nodes,bvh.nodes+bvh.numNodes);
    uint32_t oldBias=17;
    for(unsigned f=0;f<80;++f) {
        for(auto& v:vertices) {v.xyz[0]+=13; v.xyz[1]-=7; v.xyz[2]+=0.25f;}
        assert(RT_BvhRefit(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),96,oldBias,f*101,qtrue));
        oldBias=f*101;
        validate(bvh,vertices,indices,oldBias);
        assert(std::abs(cost-RT_BvhCost(&bvh))<1e-5f);
        for(unsigned i=0;i<bvh.numNodes;++i) {
            assert(bvh.nodes[i].first==topology[i].first && bvh.nodes[i].count==topology[i].count);
        }
    }
    // Disperse formerly adjacent triangles: overlap makes refitting poor.
    for(unsigned t=0;t<96;++t) for(unsigned c=0;c<3;++c)
        vertices[t*3+c].xyz[0]=float(((t*37)%96)*4+(c==1));
    assert(RT_BvhRefit(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),96,oldBias,oldBias,qtrue));
    validate(bvh,vertices,indices,oldBias);
    assert(RT_BvhCost(&bvh)>cost*1.5f);
    assert(!RT_BvhRefit(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),95,oldBias,oldBias,qtrue));
    indices[0]=999999;
    assert(!RT_BvhRefit(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),96,oldBias,oldBias,qtrue));
    indices[0]=0; vertices[0].xyz[0]=std::numeric_limits<float>::quiet_NaN();
    assert(!RT_BvhRefit(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),96,oldBias,oldBias,qtrue));
    vertices[0].xyz[0]=std::numeric_limits<float>::infinity();
    assert(!RT_BvhRefit(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),96,oldBias,oldBias,qtrue));
    vertices[0].xyz[0]=-std::numeric_limits<float>::infinity();
    assert(!RT_BvhRefit(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),96,oldBias,oldBias,qtrue));
    vertices[0].xyz[0]=0.0f;
    RT_BvhFree(&bvh); assert(!bvh.nodes && !bvh.tris && !bvh.numNodes);
    // Long, overlapping triangles have the widest centroid extent in X,
    // but separate into two tight Y bands. The split must evaluate Y too.
    vertices.resize(64*3); indices.resize(vertices.size());
    for (unsigned t=0;t<64;++t) for(unsigned c=0;c<3;++c) {
        auto& v=vertices[t*3+c]; indices[t*3+c]=t*3+c;
        v.xyz[0]=float(t*2)+(c==0?-500.0f:c==1?500.0f:0.0f);
        v.xyz[1]=(t%2?10.0f:-10.0f)+float(c==2);
        v.xyz[2]=0;
    }
    assert(RT_BvhAppend(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),64,0,qfalse,&no,&to));
    const auto& root=bvh.nodes[0]; assert(!root.count);
    assert(bvh.nodes[root.first].bmax[1] < bvh.nodes[root.first+1].bmin[1]);
    validate(bvh,vertices,indices,0);
    RT_BvhFree(&bvh);
    // All-3-axes-active fast path in RT_BvhBestSplitAllAxes + Inf rejection in RT_BvhAppend.
    vertices.resize(128*3); indices.resize(vertices.size());
    for (unsigned t=0;t<128;++t) for(unsigned c=0;c<3;++c) {
        auto& v=vertices[t*3+c]; indices[t*3+c]=t*3+c;
        v.xyz[0]=float((t&7)*10+(c==1));
        v.xyz[1]=float(((t>>3)&3)*10+(c==2));
        v.xyz[2]=float((t>>5)*10+(c==1?0.5f:0.0f));
    }
    assert(RT_BvhAppend(&bvh,vertices.data(),unsigned(vertices.size()),indices.data(),128,0,qtrue,&no,&to));
    assert(bvh.numNodes>1);
    validate(bvh,vertices,indices,0);
    RT_BvhFree(&bvh);
    // Large RT_BvhGrow caps slack to 25% (avoiding 2x power-of-two VA bloat on 32-bit)
    // and RT_BvhReserveExact allocates the exact count without over-allocating.
    void *largeBuf = nullptr; uint32_t largeCap = 0;
    assert(RT_BvhGrow(&largeBuf, &largeCap, 0, 70000u, sizeof(uint32_t)));
    assert(largeBuf && largeCap == 70000u + (70000u >> 2));
    assert(RT_BvhGrow(&largeBuf, &largeCap, 0, 140000u, sizeof(uint32_t)));
    assert(largeBuf && largeCap == 140000u + (140000u >> 2));
    RT_HostFree(largeBuf); largeBuf = nullptr; largeCap = 0;
    assert(RT_BvhReserveExact(&largeBuf, &largeCap, 0, 100000u, sizeof(uint32_t)));
    assert(largeBuf && largeCap == 100000u);
    RT_HostFree(largeBuf);
    std::puts("BVH refit: translation, deformation, quality, invalid input and cleanup PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix='rtx-bvh-') as temp:
            path = Path(temp)
            cpp = path / 'refit.cpp'
            exe = path / ('refit.exe' if os.name == 'nt' else 'refit')
            cpp.write_text(source, encoding='utf-8')
            built = subprocess.run([compiler, *compiler_target_args(compiler), '-std=c++17', str(cpp), '-o', str(exe)],
                                   cwd=path, capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run([str(exe)], cwd=path, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
