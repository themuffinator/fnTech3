"""Read Holomatch master server lists as stvoyHM.exe 1.20 does.

Retail Holomatch reads a master's getserversResponse as text: after each
backslash eight hex digits of address and four of port, ending at "\\EOT"
(CL_ServersResponsePacket 0x40e6e0). These tests compile the production
parser (code/client/client_stvef_masters.hpp) and run it on synthetic lists
with documentation addresses, well-formed and damaged, and check that the
client hands Holomatch's lists to it
(docs/fntech3/2026-10-24-stvef-playability.md).
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from compiler_support import compiler_target_args

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 0
    for i in range(opening, len(source)):
        if source[i] == '{':
            depth += 1
        elif source[i] == '}':
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise AssertionError(signature)


CHECKS = r'''
#include "code/client/client_stvef_masters.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int Parse( const std::string &text, std::vector<STVEFMasterEntry> &out, int max = 256 ) {
    // an exact-size copy, so a read past the packet is a sanitizer error
    std::vector<std::uint8_t> bytes( text.begin(), text.end() );
    out.assign( max > 0 ? max : 1, STVEFMasterEntry{} );
    const std::uint8_t *data = bytes.empty() ? nullptr : bytes.data();
    return CL_STVEFParseMasterList( data, data ? data + bytes.size() : nullptr, out.data(), max );
}

static void Expect( const STVEFMasterEntry &e, int a, int b, int c, int d, int port ) {
    assert( e.ip[0] == a && e.ip[1] == b && e.ip[2] == c && e.ip[3] == d );
    assert( e.port == port );
}

int main() {
    const std::string head = std::string( 4, '\xff' ) + "getserversResponse ";
    std::vector<STVEFMasterEntry> out;
    // two servers, upper and lower case, ended by \EOT and its padding
    assert( Parse( head + "\\C00002016D38\\c63364076d39\\EOT" + std::string( 3, '\0' ), out ) == 2 );
    Expect( out[0], 192, 0, 2, 1, 27960 );
    Expect( out[1], 198, 51, 100, 7, 27961 );
    // no \EOT: an entry counts only when a backslash follows it
    assert( Parse( head + "\\C00002016D38\\CB0071096D38\\", out ) == 2 );
    Expect( out[1], 203, 0, 113, 9, 27960 );
    assert( Parse( head + "\\C00002016D38\\CB0071096D38", out ) == 1 );
    // a short entry at the end of the packet is not read past
    for ( int cut = 1; cut < 13; ++cut ) {
        assert( Parse( head + "\\C00002016D38\\" + std::string( "CB0071096D38" ).substr( 0, cut ), out ) == 1 );
    }
    // a character that is not a hex digit ends the list
    assert( Parse( head + "\\C00002016D38\\C0000G016D38\\C00002036D38\\", out ) == 1 );
    // Quake III's binary entries are not Holomatch's
    assert( Parse( head + std::string( "\\\xc0\x00\x02\x01\x6d\x38\\EOT", 11 ), out ) == 0 );
    // an empty list, nothing before the first backslash, nothing at all
    assert( Parse( head + "\\EOT" + std::string( 3, '\0' ), out ) == 0 );
    assert( Parse( head, out ) == 0 );
    assert( Parse( "", out ) == 0 );
    assert( CL_STVEFParseMasterList( nullptr, nullptr, nullptr, 4 ) == 0 );
    // text before the first entry is skipped, as retail skips to its first backslash
    assert( Parse( head + "junk\\C00002016D38\\", out ) == 1 );
    // at most `max` entries a packet: retail stops at 256
    std::string many = head;
    for ( int i = 0; i < 300; ++i ) {
        char entry[16];
        std::snprintf( entry, sizeof( entry ), "\\C00002%02X6D38", i & 0xff );
        many += entry;
    }
    many += "\\";
    assert( Parse( many, out, 256 ) == 256 );
    Expect( out[255], 192, 0, 2, 255, 27960 );
    assert( Parse( many, out, 3 ) == 3 );
    assert( Parse( many, out, 0 ) == 0 );
    std::puts( "ok" );
    return 0;
}
'''


class STVEFMasterListTests(unittest.TestCase):
    def test_parser_reads_retail_text_lists(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if not compiler:
            self.skipTest('C++17 compiler unavailable')
        (ROOT / '.tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='stvef-masters-', dir=ROOT / '.tmp') as folder:
            cpp, exe = Path(folder) / 'probe.cpp', Path(folder) / 'probe.exe'
            cpp.write_text(CHECKS, encoding='utf-8')
            sanitizer = [] if os.name == 'nt' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
            built = subprocess.run([compiler, *compiler_target_args(compiler), '-std=c++17', '-O1', '-Wall',
                                    '-D_CRT_SECURE_NO_WARNINGS', *sanitizer, '-I', str(ROOT), str(cpp), '-o',
                                    str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertEqual(ran.stdout.strip(), 'ok')

    def test_client_reads_holomatch_lists_as_text(self):
        client = (ROOT / 'code/client/cl_main.cpp').read_text(encoding='utf-8')
        self.assertIn('#include "client_stvef_masters.hpp"', client)
        packet = function(client, 'static void CL_ServersResponsePacket( const netadr_t* from, msg_t *msg, qboolean extended ) {')
        self.assertIn('const bool holomatchText = Com_GameIsSTVEFMP() && !extended;', packet)
        self.assertIn('numservers = CL_STVEFMasterAddresses( buffptr, buffend, addresses );', packet)
        self.assertIn('while (!holomatchText && buffptr + 1 < buffend)', packet)
        convert = function(client, 'static int CL_STVEFMasterAddresses( const byte *buffptr, const byte *buffend, netadr_t *addresses )')
        self.assertIn('CL_STVEFParseMasterList( buffptr, buffend, entries, kMaxServersPerPacket )', convert)
        self.assertIn('addresses[i].type = NA_IP;', convert)
        self.assertIn('addresses[i].port = BigShort( static_cast<short>( entries[i].port ) );', convert)

    def test_globalservers_uses_holomatch_zero_based_master_indices(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if not compiler:
            self.skipTest('C++17 compiler unavailable')
        client = (ROOT / 'code/client/cl_main.cpp').read_text(encoding='utf-8')
        browse = function(client, 'static void CL_GlobalServers_f( void ) {')
        harness = r'''
#include <array>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#define USE_IPV6 1
#define MAX_MASTER_SERVERS 5
#define GAMENAME_FOR_MASTER "Quake3Arena"
#define NET_ENABLEV4 1
enum { NA_UNSPEC = 0, NA_IP = 4, NA_IP6 = 5, NA_MULTICAST6 = 6 };
enum { NS_CLIENT = 0, NS_SERVER = 1 };
enum { AS_GLOBAL = 2 };
struct netadr_t { int type; short port; std::string host; };
static struct { int numglobalservers; int pingUpdateSource; } cls;
static std::vector<std::string> cmdArgs;
static std::map<std::string, std::string> cvarStrings;
static std::map<std::string, int> cvarInts;
static std::map<std::string, float> cvarFloats;
static std::vector<std::string> cbuf;
static std::vector<std::string> prints;
static std::vector<std::pair<netadr_t, std::string>> sent;
static bool isSTVEFMP = false;
static bool isQ3Test = false;

static int Com_GameIsQ3Test( void ) { return isQ3Test ? 1 : 0; }
static int Com_GameIsSTVEFMP( void ) { return isSTVEFMP ? 1 : 0; }
static int Com_GameMasterPort( void ) { return isSTVEFMP ? 27953 : 27950; }
static const char *Com_GameMasterQueryName( void ) { return isSTVEFMP ? "EliteForce" : "Quake3Arena"; }
static void CL_Q3TestGlobalServers_f( void ) { assert( false ); }
static int Cmd_Argc( void ) { return static_cast<int>( cmdArgs.size() ); }
static const char *Cmd_Argv( int i ) { return ( i >= 0 && i < static_cast<int>( cmdArgs.size() ) ) ? cmdArgs[i].c_str() : ""; }
static const char *Cmd_ArgsFrom( int start ) {
    static std::string joined;
    joined.clear();
    for ( int i = start; i < static_cast<int>( cmdArgs.size() ); ++i ) {
        if ( i > start ) joined += ' ';
        joined += cmdArgs[i];
    }
    return joined.c_str();
}
static void Com_sprintf( char *dest, int size, const char *fmt, ... ) {
    va_list ap; va_start( ap, fmt ); std::vsnprintf( dest, static_cast<size_t>( size ), fmt, ap ); va_end( ap );
}
static void Q_strcat( char *dest, int size, const char *src ) {
    const size_t len = std::strlen( dest );
    std::snprintf( dest + len, static_cast<size_t>( size ) - len, "%s", src );
}
static void Com_Printf( const char *fmt, ... ) {
    char buf[1024]; va_list ap; va_start( ap, fmt ); std::vsnprintf( buf, sizeof( buf ), fmt, ap ); va_end( ap );
    prints.emplace_back( buf );
}
static const char *Cvar_VariableString( const char *name ) {
    auto it = cvarStrings.find( name );
    return it == cvarStrings.end() ? "" : it->second.c_str();
}
static int Cvar_VariableIntegerValue( const char *name ) {
    auto it = cvarInts.find( name );
    return it == cvarInts.end() ? 0 : it->second;
}
static float Cvar_VariableValue( const char *name ) {
    auto it = cvarFloats.find( name );
    return it == cvarFloats.end() ? 0.0f : it->second;
}
static void Cbuf_AddText( const char *text ) { cbuf.emplace_back( text ); }
static short BigShort( short s ) { return static_cast<short>( ( ( s & 0xff ) << 8 ) | ( ( s >> 8 ) & 0xff ) ); }
static int NET_StringToAdr( const char *s, netadr_t *a, int ) {
    a->host = s;
    if ( std::strstr( s, "ipv6" ) ) {
        a->type = NA_IP6; a->port = 0; return 2;
    }
    if ( const char *colon = std::strchr( s, ':' ) ) {
        a->type = NA_IP; a->port = BigShort( static_cast<short>( std::atoi( colon + 1 ) ) ); return 1;
    }
    a->type = NA_IP; a->port = 0; return 2;
}
static const char *NET_AdrToStringwPort( const netadr_t *a ) { return a->host.c_str(); }
static void NET_OutOfBandPrint( int sock, const netadr_t *adr, const char *fmt, ... ) {
    assert( sock == NS_SERVER );
    char buf[1024]; va_list ap; va_start( ap, fmt ); std::vsnprintf( buf, sizeof( buf ), fmt, ap ); va_end( ap );
    sent.emplace_back( *adr, std::string( buf ) );
}
''' + browse + r'''

static void Run( std::vector<std::string> args ) {
    cmdArgs = std::move( args );
    cbuf.clear(); prints.clear(); sent.clear();
    cls.numglobalservers = 0; cls.pingUpdateSource = 0;
    CL_GlobalServers_f();
}

int main() {
    cvarStrings["sv_master1"] = "master1.example";
    cvarStrings["sv_master2"] = "efmaster.tjps.eu";
    cvarStrings["sv_master3"] = "master3.example:28000";
    cvarStrings["sv_master4"] = "ipv6.master.example";
    cvarStrings["sv_master5"] = "master5.example";

    // Holomatch: 0-4 map directly to sv_master1..sv_master5 (INTERNET1..INTERNET5).
    isSTVEFMP = true;
    cvarFloats["fs_restrict"] = 0.0f;
    Run( { "globalservers", "0", "24", "full", "empty" } );
    assert( cbuf.empty() && sent.size() == 1 );
    assert( sent[0].first.host == "master1.example" && sent[0].first.port == BigShort( 27953 ) );
    assert( sent[0].second == "getservers 24 full empty" );
    assert( cls.numglobalservers == -1 && cls.pingUpdateSource == AS_GLOBAL );

    // INTERNET2 in vm/ui.qvm sends `globalservers 1 24 ...`, reaching sv_master2.
    Run( { "globalservers", "1", "24", "full", "empty" } );
    assert( sent.size() == 1 && sent[0].first.host == "efmaster.tjps.eu" && sent[0].first.port == BigShort( 27953 ) );
    assert( sent[0].second == "getservers 24 full empty" );

    // Explicit host:port keeps its port; master 4 reaches sv_master5.
    Run( { "globalservers", "2", "24" } );
    assert( sent.size() == 1 && sent[0].first.port == BigShort( 28000 ) && sent[0].second == "getservers 24" );
    Run( { "globalservers", "4", "24" } );
    assert( sent.size() == 1 && sent[0].first.host == "master5.example" && sent[0].second == "getservers 24" );

    // Out-of-range master indices print retail 0-4 usage and send nothing.
    for ( const char *bad : { "-1", "5" } ) {
        Run( { "globalservers", bad, "24" } );
        assert( sent.empty() && cbuf.empty() && !prints.empty() && prints[0].find( "0-4" ) != std::string::npos );
    }

    // Retail fs_restrict appends " demo" (stvoyHM.exe 0x4102b4).
    cvarFloats["fs_restrict"] = 1.0f;
    Run( { "globalservers", "1", "24", "full" } );
    assert( sent.size() == 1 && sent[0].second == "getservers 24 full demo" );
    cvarFloats["fs_restrict"] = 0.0f;

    // IPv6 getserversExt names EliteForce rather than Quake3Arena (verified live on efmaster.tjps.eu).
    cvarInts["net_enabled"] = NET_ENABLEV4;
    Run( { "globalservers", "3", "24", "full" } );
    assert( sent.size() == 1 && sent[0].second == "getserversExt EliteForce 24 full" );
    cvarInts["net_enabled"] = 0;
    Run( { "globalservers", "3", "24", "full" } );
    assert( sent.size() == 1 && sent[0].second == "getserversExt EliteForce 24 ipv6 full" );

    // Other profiles keep ioquake3's 0 = all and 1-5 = sv_master1..sv_master5.
    isSTVEFMP = false;
    cvarFloats["fs_restrict"] = 1.0f;
    Run( { "globalservers", "0", "68", "full", "empty" } );
    assert( sent.empty() && cbuf.size() == 5 );
    assert( cbuf[0] == "globalservers 1 68 full empty\n" && cbuf[4] == "globalservers 5 68 full empty\n" );
    Run( { "globalservers", "1", "68", "full" } );
    assert( sent.size() == 1 && sent[0].first.host == "master1.example" && sent[0].first.port == BigShort( 27950 ) );
    assert( sent[0].second == "getservers 68 full" );
    Run( { "globalservers", "5", "68" } );
    assert( sent.size() == 1 && sent[0].first.host == "master5.example" );
    cvarInts["net_enabled"] = NET_ENABLEV4;
    Run( { "globalservers", "4", "68" } );
    assert( sent.size() == 1 && sent[0].second == "getserversExt Quake3Arena 68" );
    Run( { "globalservers", "6", "68" } );
    assert( sent.empty() && !prints.empty() && prints[0].find( "0-5" ) != std::string::npos );

    std::puts( "globalservers ok" );
    return 0;
}
'''
        (ROOT / '.tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='stvef-globalservers-', dir=ROOT / '.tmp') as folder:
            cpp, exe = Path(folder) / 'probe.cpp', Path(folder) / 'probe.exe'
            cpp.write_text(harness, encoding='utf-8')
            sanitizer = [] if os.name == 'nt' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
            built = subprocess.run([compiler, *compiler_target_args(compiler), '-std=c++17', '-O1', '-Wall',
                                    '-Werror', '-D_CRT_SECURE_NO_WARNINGS', *sanitizer, '-I', str(ROOT),
                                    str(cpp), '-o', str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertEqual(ran.stdout.strip(), 'globalservers ok')

    def test_server_info_writes_holomatch_text_nettype(self):
        client = (ROOT / 'code/client/cl_main.cpp').read_text(encoding='utf-8')
        info_fn = function(client, 'void CL_ServerInfoPacket( const netadr_t *from, msg_t *msg ) {')
        self.assertIn('if ( Com_GameIsSTVEFMP() ) {', info_fn)
        self.assertIn('Info_SetValueForKey( ping.info, "nettype", isUdp ? "udp" : "???" );', info_fn)
        self.assertIn('Info_SetValueForKey( ping.info, "nettype", va( "%d", type ) );', info_fn)

    def test_extended_response_parses_mixed_ipv6_and_holomatch_hex_ipv4(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if not compiler:
            self.skipTest('C++17 compiler unavailable')
        client = (ROOT / 'code/client/cl_main.cpp').read_text(encoding='utf-8')
        packet = function(client, 'static void CL_ServersResponsePacket( const netadr_t* from, msg_t *msg, qboolean extended ) {')
        self.assertIn('CL_STVEFParseMasterEntry( buffptr, buffend, extended != qfalse, entry )', packet)
        harness = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "code/client/client_stvef_masters.hpp"

int main() {
    // Mixed getserversExtResponse body as returned by efmaster.tjps.eu:
    // '\' followed by 12 ASCII hex digits can be terminated by '/' (next IPv6 entry)
    // when allowSlash=true, and rejected when allowSlash=false.
    const char *mixed = "5D836B606D39/next";
    STVEFMasterEntry entry{};
    assert(!CL_STVEFParseMasterEntry(reinterpret_cast<const std::uint8_t *>(mixed),
        reinterpret_cast<const std::uint8_t *>(mixed + std::strlen(mixed)), false, entry));
    assert(CL_STVEFParseMasterEntry(reinterpret_cast<const std::uint8_t *>(mixed),
        reinterpret_cast<const std::uint8_t *>(mixed + std::strlen(mixed)), true, entry));
    assert(entry.ip[0] == 0x5D && entry.ip[1] == 0x83 && entry.ip[2] == 0x6B && entry.ip[3] == 0x60);
    assert(entry.port == 0x6D39);
    std::puts("mixed ext ok");
    return 0;
}
'''
        (ROOT / '.tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='stvef-ext-masters-', dir=ROOT / '.tmp') as folder:
            cpp, exe = Path(folder) / 'probe.cpp', Path(folder) / 'probe.exe'
            cpp.write_text(harness, encoding='utf-8')
            sanitizer = [] if os.name == 'nt' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
            built = subprocess.run([compiler, *compiler_target_args(compiler), '-std=c++17', '-O1', '-Wall',
                                    '-Werror', '-D_CRT_SECURE_NO_WARNINGS', *sanitizer, '-I', str(ROOT),
                                    str(cpp), '-o', str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertEqual(ran.stdout.strip(), 'mixed ext ok')


if __name__ == '__main__':
    unittest.main()
