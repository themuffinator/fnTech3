"""Exercise bounded early archive identity independently of filesystem startup."""
from pathlib import Path
import shutil, struct, subprocess, tempfile, unittest
from compiler_support import compiler_target_args
ROOT=Path(__file__).resolve().parents[1]


def metadata_pak(profile, comment=b''):
    # Synthetic directory metadata only: deliberately no retail payloads.
    entries={
        'q3': [('default.cfg',1737,0x9a18b2fd),('maps/q3dm6.bsp',4408212,0x9fef9a4b)],
        'ql': [('default.cfg',1580,0xc6c9f233),('maps/campgrounds.bsp',2924532,0x0ddc0f1d)],
        'rtcw-sp': [('default.cfg',2237,0x844222c3),('maps/escape1.bsp',12366352,0x5f08b87c)],
        'rtcw-mp': [('default.cfg',1372,0x91dfaca0),('maps/mp_beach.bsp',7343512,0x77533d56)],
        'wolfet': [('default.cfg',1496,0x061b5285),('maps/goldrush.bsp',14757996,0x7ebac2f4)],
        'stvef': [('default.cfg',2330,0xd7ab74a1),('maps/borg1.bsp',8142016,0x4e7d14d6)],
        'alice': [('default.cfg',1322,0x3781148b),('maps/garden1.bsp',6323368,0xcb85fdae)],
        'fakk2': [('menu.cfg',413,0x609b5da3),('maps/fakkhouse.bsp',4700748,0xb72ef3a6)],
        'mohaa': [('default.cfg',1856,0xde36f158),('ubersound/ubersound.scr',173320,0xf462d126)],
    }[profile]
    local=bytearray();directory=bytearray()
    for name,length,crc in entries:
        name=name.encode();offset=len(local)
        local+=struct.pack('<I5H3I2H',0x04034b50,20,0,0,0,0,crc,1,length,len(name),0)+name+b'x'
        directory+=struct.pack('<I6H3I5H2I',0x02014b50,20,20,0,0,0,0,crc,1,length,len(name),0,0,0,0,0,offset)+name
    return bytes(local+directory+struct.pack('<I4H2IH',0x06054b50,0,0,2,2,len(directory),len(local),len(comment))+comment)


class ProfileMarkerFilesystemTests(unittest.TestCase):
    def test_filesystem_entries_and_unrepresentable_paths(self):
        compiler=shutil.which('clang++') or shutil.which('g++')
        if not compiler:self.skipTest('C++ compiler unavailable')
        harness=r'''
#include "game_profile.h"
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <string>
int main(int argc,char **argv) {
 assert(argc==3 || argc==4);
 const unsigned expected=std::strtoul(argv[2],nullptr,10);
 assert(Com_ProbeGameProfileMarkers(nullptr)==0 && Com_ProbeGameProfileMarkers("")==0);
 std::string candidate=argv[1];
 if(argc==4)candidate+="/caf\xc3\xa9";
 assert(Com_ProbeGameProfileMarkers(candidate.c_str())==expected);
 comGameMarkerInputs_t inputs={"auto",expected,COM_GAME_MARKER_QUAKELIVE,0};
 auto detected=Com_DetectGameProfileMarkers(&inputs);
 if(expected & COM_GAME_MARKER_UNRECOGNIZED_PAK) {
  assert(detected.status==COM_GAME_DETECTION_UNRECOGNIZED_PAK && !detected.profile);
  assert(detected.evidence==COM_GAME_EVIDENCE_BASE_PATH);
 }
 inputs.requestedProfile="q3";
 assert(Com_DetectGameProfileMarkers(&inputs).profile->id==COM_GAME_QUAKE3);
 const std::string invalid=std::string(argv[1])+"/\xff\xfe";
 assert(Com_ProbeGameProfileMarkers(invalid.c_str())==0);
 const std::string huge(40000,'x');
 assert(Com_ProbeGameProfileMarkers(huge.c_str())==0);
}
'''
        scratch=ROOT/'.tmp';scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='profile-markers-',dir=scratch) as folder:
            cpp=Path(folder)/'probe.cpp';exe=Path(folder)/'probe.exe';fixture=Path(folder)/'fixture'
            base=fixture/'baseq3';base.mkdir(parents=True)
            cpp.write_text(harness)
            subprocess.run([compiler,*compiler_target_args(compiler),'-std=c++17','-I',str(ROOT/'code/qcommon'),str(cpp),str(ROOT/'code/qcommon/game_profile.cpp'),'-o',str(exe)],check=True,capture_output=True,text=True)
            def check(expected, unicode=False):
                run=subprocess.run([str(exe),str(fixture),str(expected)]+(["unicode"] if unicode else []),capture_output=True,text=True)
                self.assertEqual(run.returncode,0,run.stdout+run.stderr)
            check(0)
            q3=base/'pak0.pk3';ql=base/'pak00.pk3'
            q3.mkdir();check(0);q3.rmdir()
            for payload in (b'',b'x',b'PK\x03\x04',metadata_pak('q3')[:-1]):
                q3.write_bytes(payload);check(4)
            q3.write_bytes(metadata_pak('q3'));check(1)
            ql.write_bytes(metadata_pak('ql'));check(3)
            q3.unlink();check(2)
            # Valid-looking metadata under the other profile's filename is not evidence.
            ql.write_bytes(metadata_pak('q3'));check(4);ql.unlink()
            for profile,wrong_name in (('ql',q3),('q3',ql)):
                wrong_name.write_bytes(metadata_pak(profile));check(4);wrong_name.unlink()
            q3.write_bytes(metadata_pak('q3',b'comment'));check(1)
            q3.write_bytes(metadata_pak('q3',b'x'*65535));check(1)
            # The filesystem normalizes ASCII case and separators before lookup.
            q3.write_bytes(metadata_pak('q3').replace(b'maps/q3dm6.bsp',b'MAPS\\Q3DM6.BSP'));check(1)
            original=metadata_pak('q3');eocd=len(original)-22;central=original.index(b'PK\x01\x02')
            mutations=[(eocd+4,b'\x01\x00'),(eocd+10,b'\xff\xff'),
                       (eocd+12,struct.pack('<I',9*1024*1024)),
                       (eocd+16,struct.pack('<I',0xfffffff0)),
                       (central,b'bad!'),(central+28,b'\xff\xff'),
                       (central+8,b'\x01\x00'),(central+10,b'\x63\x00'),
                       (central+42,struct.pack('<I',0xfffffff0)),
                       (central+16,b'\x00\x00\x00\x00')]
            for offset,value in mutations:
                malformed=bytearray(original);malformed[offset:offset+len(value)]=value
                q3.write_bytes(malformed);check(4)
            unicode=fixture/'caf\u00e9';(unicode/'baseq3').mkdir(parents=True)
            (unicode/'baseq3/pak0.pk3').write_bytes(metadata_pak('q3'));check(1,True)
            q3.unlink()
            main=fixture/'main';main.mkdir()
            sp=main/'pak0.pk3';mp=main/'mp_pak0.pk3'
            sp.write_bytes(metadata_pak('rtcw-sp'));check(8)
            mp.write_bytes(metadata_pak('rtcw-mp'));check(24)
            q3.write_bytes(metadata_pak('q3'));check(25);q3.unlink()
            sp.unlink();check(16)
            for payload in (b'',b'PK\x03\x04',metadata_pak('rtcw-mp')[:-1],metadata_pak('rtcw-sp')):
                mp.write_bytes(payload);check(4)
            mp.unlink()
            sp.write_bytes(metadata_pak('rtcw-mp'));check(4)
            sp.write_bytes(metadata_pak('rtcw-sp',b'comment'));check(8)
            # Medal of Honor's base pak is main/Pak0.pk3, which is RTCW's
            # main/pak0.pk3 on a case-insensitive filesystem. Only the contents
            # decide: each title's pak is recognized by its own identity, and one
            # title's probe does not condemn the other's installation.
            sp.unlink()
            moh=main/'Pak0.pk3'
            moh.write_bytes(metadata_pak('mohaa'));check(1<<15)
            moh.write_bytes(metadata_pak('q3'));check(4)
            moh.unlink()
            # Retail Elite Force CD and GOG installations name the folder BaseEF
            # (capital B) rather than baseEF; probing resolves it case-insensitively.
            ef=fixture/'BaseEF';ef.mkdir()
            (ef/'pak0.pk3').write_bytes(metadata_pak('stvef'));check((1<<6)|(1<<7))
            if not (fixture/'baseEF').exists():
                # On case-sensitive filesystems neither of two folded names wins.
                alias=fixture/'BASEEF';alias.mkdir();check(0)
                exact=fixture/'baseEF';exact.mkdir()
                (exact/'pak0.pk3').write_bytes(metadata_pak('stvef'));check((1<<6)|(1<<7))
                (exact/'pak0.pk3').unlink();exact.rmdir();alias.rmdir()
            (ef/'pak0.pk3').unlink();ef.rmdir()
            # Multiple directories in the same scan must retain all markers.
            expected=0
            for folder,profile,marker in [('EtMain','wolfet',5),('base','alice',13),('fakk','fakk2',14)]:
                directory=fixture/folder;directory.mkdir()
                (directory/'Pak0.PK3').write_bytes(metadata_pak(profile))
                expected |= 1<<marker
                check(expected)

    def test_case_insensitive_gamedir_resolution_for_baseef(self):
        compiler=shutil.which('clang++') or shutil.which('g++')
        if not compiler:self.skipTest('C++ compiler unavailable')
        files_src=(ROOT/'code/qcommon/files.c').read_text(encoding='utf-8')
        start=files_src.index('static const char *FS_ResolveGameDirOnDisk(')
        end=files_src.index('\n}\n', start)+3
        fn=files_src[start:end]
        harness=r'''
#include <cassert>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
typedef int qboolean;
enum { qfalse = 0, qtrue = 1 };
static int Q_stricmp(const char *a, const char *b) {
    for (;; ++a, ++b) {
        const int ca = std::tolower(static_cast<unsigned char>(*a));
        const int cb = std::tolower(static_cast<unsigned char>(*b));
        if (ca != cb || !ca) return ca - cb;
    }
}
static void Q_strncpyz(char *dest, const char *src, int destsize) {
    std::snprintf(dest, static_cast<size_t>(destsize), "%s", src);
}
static std::vector<std::string> diskDirs;
static char *FS_BuildOSPath(const char *base, const char *game, const char *) {
    static char buf[256];
    std::snprintf(buf, sizeof(buf), "%s/%s", base, game);
    return buf;
}
static qboolean Sys_IsDirectory(const char *ospath) {
    if (!std::strcmp(ospath, "/install")) return qtrue;
    for (const auto &d : diskDirs) {
        if (std::string("/install/") + d == ospath) return qtrue;
    }
    return qfalse;
}
static char **Sys_ListFiles(const char *, const char *, const char *, int *numfiles, int) {
    *numfiles = static_cast<int>(diskDirs.size());
    char **out = new char*[diskDirs.size() + 1];
    for (size_t i = 0; i < diskDirs.size(); ++i) {
        out[i] = new char[diskDirs[i].size() + 1];
        std::memcpy(out[i], diskDirs[i].c_str(), diskDirs[i].size() + 1);
    }
    out[diskDirs.size()] = nullptr;
    return out;
}
static void Sys_FreeFileList(char **list) {
    for (int i = 0; list[i]; ++i) delete[] list[i];
    delete[] list;
}
''' + fn + r'''
int main() {
    char buf[64];
    // Retail BaseEF on a case-sensitive filesystem resolves to "BaseEF".
    diskDirs = { "BaseEF", "Docs" };
    assert(std::string(FS_ResolveGameDirOnDisk("/install", "baseEF", buf, sizeof(buf))) == "BaseEF");
    // Exact case wins without scanning or renaming.
    diskDirs = { "baseEF", "BaseEF" };
    assert(std::string(FS_ResolveGameDirOnDisk("/install", "baseEF", buf, sizeof(buf))) == "baseEF");
    // Ambiguous case variants without exact match do not guess.
    diskDirs = { "BaseEF", "BASEEF" };
    assert(std::string(FS_ResolveGameDirOnDisk("/install", "baseEF", buf, sizeof(buf))) == "baseEF");
    // Multi-component paths are never resolved across separators.
    diskDirs = { "BaseEF" };
    assert(std::string(FS_ResolveGameDirOnDisk("/install", "baseEF/sub", buf, sizeof(buf))) == "baseEF/sub");
    std::puts("ok");
    return 0;
}
'''
        scratch=ROOT/'.tmp';scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='fs-gamedir-',dir=scratch) as folder:
            cpp=Path(folder)/'probe.cpp';exe=Path(folder)/'probe.exe'
            cpp.write_text(harness,encoding='utf-8')
            built=subprocess.run([compiler,*compiler_target_args(compiler),'-std=c++17','-O1','-Wall','-Werror',str(cpp),'-o',str(exe)],capture_output=True,text=True,timeout=60)
            self.assertEqual(built.returncode,0,built.stdout+built.stderr)
            ran=subprocess.run([str(exe)],capture_output=True,text=True,timeout=30)
            self.assertEqual(ran.returncode,0,ran.stdout+ran.stderr)
            self.assertEqual(ran.stdout.strip(),'ok')


if __name__=='__main__':unittest.main()
