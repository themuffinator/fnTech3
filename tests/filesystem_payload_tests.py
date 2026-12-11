"""Execute whole-file loading against short reads and ZIP payload failures."""
from pathlib import Path
import shutil, subprocess, tempfile, unittest
from compiler_support import compiler_target_args
ROOT=Path(__file__).resolve().parents[1]
class FilesystemPayloadTests(unittest.TestCase):
    def test_failed_payload_is_not_published_or_journaled(self):
        cc=shutil.which('clang++') or shutil.which('g++')
        if not cc:self.skipTest('C++ compiler unavailable')
        source=(ROOT/'code/qcommon/files.c').read_text()
        start=source.index('int FS_ReadFile( const char *qpath, void **buffer ) {')
        function=source[start:source.index('\n}',start)+2]
        shared=(ROOT/'code/qcommon/q_shared.c').read_text()
        def extract(text, signature):
            begin=text.index(signature)
            return text[begin:text.index('\n}',begin)+2]
        crc=extract(shared,'unsigned int crc32_buffer(')
        validator=extract(source,'static qboolean FS_ZipPayloadMatches(')
        profile=extract(source,'int FS_ReadProfileFile( const char *qpath, void **buffer ) {')
        alloc_start=source.index('#define FS_HEAP_FILE_THRESHOLD')
        alloc_end=source.index('\n}',source.index('void FS_FreeHeapFileBuffers(',alloc_start))+2
        heap_helpers=source[alloc_start:alloc_end]
        free_file=extract(source,'void FS_FreeFile( void *buffer ) {')
        stream_start=source.index('typedef struct fsTempStream_s {')
        stream_end=source.index('\n}',source.index('void FS_CloseTempStream(',stream_start))+2
        temp_stream_helpers=source[stream_start:stream_end]
        md4_source=(ROOT/'code/qcommon/md4.c').read_text()
        md4_body=md4_source[md4_source.index('struct mdfour {'):]
        harness=r'''
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using byte=unsigned char;
using fileHandle_t=int;
using qboolean=bool;
using uLong=unsigned long;
using uInt=unsigned int;
#define Z_NULL 0
constexpr bool qfalse=false,qtrue=true;
constexpr int FS_INVALID_HANDLE=0, ERR_FATAL=1, ERR_DROP=2, UNZ_OK=0;
#define S_COLOR_YELLOW ""
#define Com_Memset std::memset
#define Com_Memcpy std::memcpy
typedef struct comBlockChecksumStream_s {
 uint32_t A, B, C, D;
 uint32_t totalN;
 byte tail[64];
 int tailLen;
 qboolean hadInput;
} comBlockChecksumStream_t;
'''+md4_body+r'''
int fs_searchpaths=1,com_journalDataFile=0,fs_loadCount=0,fs_loadStack=0;
int hunkRemaining=64*1024*1024;
qboolean hunkInitialized=qtrue;
struct Cvar {int integer=0;} journal;
auto com_journal=&journal;
int readResult=4,closeResult=0,closes=0,frees=0,allocations=0,clearTemps=0;
long openLength=4;
bool streamMode=false;
std::vector<byte> streamPayload;
size_t streamOffset=0;
std::vector<long> journalLengths;
void Com_Error(int,const char*,...){std::abort();}
void Com_DPrintf(const char*,...){}
void Com_Printf(const char*,...){}
FILE *Sys_OpenTempFile(void){return std::tmpfile();}
int FS_ReadFileFromRootArchive(const char*,void**){return -1;}
long FS_FOpenFileRead(const char*,int*h,bool){*h=7;streamOffset=0;return openLength;}
int FS_FOpenProfileFileRead(const char*,int*h){*h=7;return static_cast<int>(openLength);}
qboolean Hunk_IsInitialized(void){return hunkInitialized;}
int Hunk_MemoryRemaining(void){return hunkRemaining;}
void Hunk_ClearTempMemory(void){++clearTemps;}
byte* Hunk_AllocateTempMemory(int n){++allocations;return static_cast<byte*>(std::malloc(n));}
void Hunk_FreeTempMemory(void*p){++frees;std::free(p);}
int FS_Read(void*p,int n,int h){
 if(h==3){assert(n==sizeof(long));std::memcpy(p,&openLength,n);return n;}
 assert(h==7);
 if(streamMode){
  size_t avail=streamOffset<streamPayload.size()?streamPayload.size()-streamOffset:0;
  size_t take=static_cast<size_t>(n)<avail?static_cast<size_t>(n):avail;
  if(take)std::memcpy(p,streamPayload.data()+streamOffset,take);
  streamOffset+=take;
  return static_cast<int>(take);
 }
 if(readResult>0)std::memset(p,'x',readResult);
 return readResult;
}
struct Handle {bool zipFile=true;struct {struct {int z=1;} file;} handleFiles;} fsh[8];
using unzFile=int;
struct unz_file_info {unsigned long uncompressed_size,crc;};
unsigned int crc32_buffer(const byte*,unsigned int);
uLong crc32(uLong crc, const byte *buf, uInt len){
 if(!buf)return 0UL;
 unsigned int c=static_cast<unsigned int>(crc)^0xFFFFFFFFu;
 for(uInt i=0;i<len;++i){
  c^=buf[i];
  for(int b=0;b<8;++b)c=(c&1u)?((c>>1)^0xEDB88320u):(c>>1);
 }
 return static_cast<uLong>(c^0xFFFFFFFFu);
}
int unzGetCurrentFileInfo(int,unz_file_info*info,void*,int,void*,int,void*,int){
 info->uncompressed_size=openLength;
 if(streamMode){
  info->crc=crc32_buffer(streamPayload.data(),static_cast<unsigned>(streamPayload.size())) ^ (closeResult?1u:0u);
  return 0;
 }
 std::vector<byte> payload(static_cast<size_t>(openLength), 'x');
 info->crc=crc32_buffer(payload.data(),static_cast<unsigned>(openLength)) ^ (closeResult?1u:0u);
 return 0;
}
void FS_FCloseFile(int h){assert(h==7);++closes;}
void FS_Write(const void*p,int n,int){assert(n==sizeof(long));journalLengths.push_back(*static_cast<const long*>(p));}
void FS_Flush(int){}
'''+crc+'\n'+validator+'\n'+heap_helpers+'\n'+function+'\n'+profile+'\n'+free_file+'\n'+temp_stream_helpers+r'''
int main(){
 for(int recording=0;recording<2;++recording){
  com_journalDataFile=recording?3:0;journal.integer=recording;
  for(int fault=0;fault<3;++fault){
   readResult=fault==0?3:fault==1?-1:4;closeResult=fault==2?-105:0;
   closes=frees=allocations=fs_loadCount=fs_loadStack=0;journalLengths.clear();
   void *buffer=reinterpret_cast<void*>(1);
   assert(FS_ReadFile("fixture.cfg",&buffer)==-1 && buffer==nullptr);
   assert(closes==1 && frees==1 && allocations==1 && fs_loadCount==0 && fs_loadStack==0);
   assert(journalLengths.size()==static_cast<unsigned>(recording));
   if(recording)assert(journalLengths[0]==0);
  }
 }
 com_journalDataFile=0;readResult=4;closeResult=0;
 void* buffer=nullptr;assert(FS_ReadFile("fixture.bin",&buffer)==4);
 assert(buffer && !std::memcmp(buffer,"xxxx\0",5));
 assert(fs_loadCount==1 && fs_loadStack==1);Hunk_FreeTempMemory(buffer);
 // Empty entries must still be closed and CRC checked.
 openLength=readResult=0;closeResult=-105;
 assert(FS_ReadFile("empty.bin",&buffer)==-1 && !buffer);
 closeResult=0;assert(FS_ReadFile("empty.bin",&buffer)==0 && buffer);
 assert(*static_cast<char*>(buffer)==0);Hunk_FreeTempMemory(buffer);
 // Reject unrepresentable allocations without reading, allocating, or leaking.
 for(long bad : {-1L, static_cast<long>(INT_MIN), static_cast<long>(INT_MAX)}) {
  openLength=bad;int prior=allocations;
  for(int query=0;query<2;++query){
   closes=0;buffer=reinterpret_cast<void*>(1);
   assert(FS_ReadFile("huge.bin",query?nullptr:&buffer)==-1);
   assert(closes==1 && allocations==prior && (query || !buffer));
   closes=0;buffer=reinterpret_cast<void*>(1);
   assert(FS_ReadProfileFile("huge.bin",query?nullptr:&buffer)==-1);
   assert(closes==1 && allocations==prior && (query || !buffer));
   com_journalDataFile=3;journal.integer=2;closes=0;buffer=reinterpret_cast<void*>(1);
   assert(FS_ReadFile("huge.cfg",query?nullptr:&buffer)==-1);
   assert(closes==0 && allocations==prior && (query || !buffer));
   com_journalDataFile=0;
  }
 }
 openLength=INT_MAX-1;
 assert(FS_ReadFile("largest.bin",nullptr)==INT_MAX-1);
 assert(FS_ReadProfileFile("largest.bin",nullptr)==INT_MAX-1);
 openLength=0;
 // Length-only queries preserve their existing metadata-only behavior.
 int before=allocations;assert(FS_ReadFile("fixture.bin",nullptr)==0);
 assert(allocations==before);
 // Files at or above FS_HEAP_FILE_THRESHOLD, or exceeding remaining hunk
 // headroom, bypass Hunk_AllocateTempMemory and release cleanly via FS_FreeFile
 // and FS_FreeHeapFileBuffers.
 openLength=readResult=FS_HEAP_FILE_THRESHOLD;closeResult=0;fsh[7].zipFile=false;
 before=allocations;fs_loadStack=0;clearTemps=0;buffer=nullptr;
 assert(FS_ReadFile("huge.bsp",&buffer)==FS_HEAP_FILE_THRESHOLD && buffer!=nullptr);
 assert(allocations==before && fs_loadStack==1 && fs_heapFileHead!=nullptr);
 FS_FreeFile(buffer);
 assert(fs_loadStack==0 && fs_heapFileHead==nullptr && clearTemps==1);
 // Low hunk headroom also spills to the tracked heap list and reclaims on clear.
 openLength=readResult=1024;hunkRemaining=2048;buffer=nullptr;
 assert(FS_ReadFile("tight.dat",&buffer)==1024 && buffer!=nullptr);
 assert(allocations==before && fs_loadStack==1 && fs_heapFileHead!=nullptr);
 FS_FreeHeapFileBuffers();
 assert(fs_loadStack==0 && fs_heapFileHead==nullptr);
 // Streaming MD4 must match Com_BlockChecksum bit-for-bit across edge lengths and odd chunk splits.
 for(int len : {0, 1, 55, 56, 63, 64, 65, 119, 120, 128, 1024, 300000}){
  std::vector<byte> data(static_cast<size_t>(len));
  for(int i=0;i<len;++i)data[static_cast<size_t>(i)]=static_cast<byte>((i*37+11)&0xFF);
  const unsigned expected=Com_BlockChecksum(data.empty()?reinterpret_cast<const byte*>(""):data.data(),len);
  for(int step : {1, 7, 63, 64, 65, 4096}){
   if(len>4096 && step<63)continue;
   comBlockChecksumStream_t st;
   Com_BlockChecksumBegin(&st);
   for(int off=0;off<len;off+=step){
    int n=len-off<step?len-off:step;
    Com_BlockChecksumUpdate(&st,data.data()+off,n);
   }
   assert(Com_BlockChecksumEnd(&st)==expected);
  }
 }
 // Large-file temp streams validate zip CRC, match Com_BlockChecksum, support random reads, and clean up on clear.
 streamMode=true;
 streamPayload.resize(300000);
 for(size_t i=0;i<streamPayload.size();++i)streamPayload[i]=static_cast<byte>((i*131+7)&0xFF);
 openLength=static_cast<long>(streamPayload.size());
 fsh[7].zipFile=true;closeResult=0;
 int sz=-1;unsigned int csum=0;
 assert(FS_OpenLargeFileStream("small.bsp",static_cast<int>(streamPayload.size())+1,&sz,&csum)==nullptr);
 closeResult=-1;
 assert(FS_OpenLargeFileStream("corrupt.bsp",1024,&sz,&csum)==nullptr);
 closeResult=0;
 void *stream=FS_OpenLargeFileStream("huge.bsp",1024,&sz,&csum);
 assert(stream!=nullptr && sz==static_cast<int>(streamPayload.size()));
 assert(csum==Com_BlockChecksum(streamPayload.data(),static_cast<int>(streamPayload.size())));
 byte slice[128];
 assert(FS_ReadTempStreamAt(stream,299000,slice,128) && !std::memcmp(slice,streamPayload.data()+299000,128));
 assert(FS_ReadTempStreamAt(stream,123,slice,128) && !std::memcmp(slice,streamPayload.data()+123,128));
 assert(FS_ReadTempStreamAt(stream,251,slice,128) && !std::memcmp(slice,streamPayload.data()+251,128));
 assert(!FS_ReadTempStreamAt(stream,-1,slice,1));
 assert(!FS_ReadTempStreamAt(stream,static_cast<int>(streamPayload.size()),slice,1));
 assert(FS_ReadTempStreamAt(stream,static_cast<int>(streamPayload.size()),slice,0));
 FS_CloseTempStream(stream);
 assert(fs_tempStreamHead==nullptr);
 // Unclosed streams are reclaimed by FS_FreeHeapFileBuffers().
 stream=FS_OpenLargeFileStream("leaked.bsp",1024,&sz,nullptr);
 assert(stream!=nullptr && fs_tempStreamHead!=nullptr);
 FS_FreeHeapFileBuffers();
 assert(fs_tempStreamHead==nullptr);
}
'''
        with tempfile.TemporaryDirectory() as temp:
            cpp=Path(temp)/'probe.cpp';exe=Path(temp)/'probe.exe';cpp.write_text(harness)
            subprocess.run([cc,*compiler_target_args(cc),'-std=c++17',str(cpp),'-o',str(exe)],check=True,capture_output=True,text=True)
            subprocess.run([str(exe)],check=True,capture_output=True,text=True)
if __name__=='__main__':unittest.main()
