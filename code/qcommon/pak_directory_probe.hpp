/* Copyright (C) 2026 fnTech3 contributors. GPL-2.0-or-later. */
#ifndef FNTECH3_PAK_DIRECTORY_PROBE_HPP
#define FNTECH3_PAK_DIRECTORY_PROBE_HPP

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

namespace fntech3::install {

inline unsigned LE16( const unsigned char *p )
{
	return p[0] | (unsigned( p[1] ) << 8);
}

inline std::uint32_t LE32( const unsigned char *p )
{
	return LE16( p ) | (std::uint32_t( LE16( p + 2 ) ) << 16);
}

// This is an early identity hint, not authentication or a ZIP payload validator.
// Layout: PKWARE APPNOTE 6.3.10, sections 4.3.12 and 4.3.16.
// Retail metadata observations: docs/fntech3/2026-09-08-pak-identity.md.
// A visitor may only use the name during the call. Discard all observations
// if any subsequent directory record fails validation.
template<typename Visitor>
bool ProbePakDirectory( const std::filesystem::path &path, Visitor visit )
{
	std::ifstream file( path, std::ios::binary | std::ios::ate );
	const auto end = file.tellg();
	if ( !file || end < 22 || end > std::streamoff( UINT32_MAX ) ) {
		return false;
	}
	const auto size = static_cast<std::uint32_t>( end );
	const auto tailSize = size < 65557u ? size : 65557u;
	std::vector<unsigned char> tail( tailSize );
	file.seekg( size - tailSize );
	if ( !file.read( reinterpret_cast<char *>( tail.data() ), tailSize ) ) {
		return false;
	}
	std::size_t eocd = tailSize;
	for ( std::size_t pos = tailSize - 22; ; --pos ) {
		if ( LE32( &tail[pos] ) == 0x06054b50u
			&& pos + 22u + LE16( &tail[pos + 20] ) == tailSize ) {
			eocd = pos;
			break;
		}
		if ( pos == 0 ) break;
	}
	if ( eocd == tailSize ) return false;
	const auto *e = &tail[eocd];
	const unsigned count = LE16( e + 10 );
	const std::uint32_t bytes = LE32( e + 12 ), offset = LE32( e + 16 );
	// Bound startup work. Split archives, ZIP64 and unknown layouts require an
	// explicit profile; the full filesystem remains responsible for loading.
	if ( LE16( e + 4 ) || LE16( e + 6 ) || LE16( e + 8 ) != count
		|| count == 0 || count == 65535 || bytes > 8u * 1024u * 1024u
		|| bytes < count * 47u || std::uint64_t( offset ) + bytes != size - tailSize + eocd ) {
		return false;
	}
	std::vector<unsigned char> directory( bytes );
	file.seekg( offset );
	if ( !file.read( reinterpret_cast<char *>( directory.data() ), bytes ) ) return false;
	std::size_t pos = 0;
	for ( unsigned i = 0; i < count; ++i ) {
		if ( bytes - pos < 46 ) return false;
		auto *h = directory.data() + pos;
		const unsigned nameLength = LE16( h + 28 );
		const std::size_t recordSize = 46u + nameLength + LE16( h + 30 ) + LE16( h + 32 );
		if ( LE32( h ) != 0x02014b50u || recordSize > bytes - pos
			|| !nameLength || LE16( h + 34 ) || ( LE16( h + 8 ) & 1u )
			|| ( LE16( h + 10 ) != 0 && LE16( h + 10 ) != 8 )
			|| std::uint64_t( LE32( h + 42 ) ) + 30u + nameLength + LE32( h + 20 ) > offset ) {
			return false;
		}
		// Match FS_ConvertFilename in files.c so a second spelling cannot
		// hide a duplicate or a conflicting identity. Never truncate at NUL.
		auto *name = reinterpret_cast<char *>( h + 46 );
		for ( unsigned j = 0; j < nameLength; ++j ) {
			char &c = name[j];
			if ( !c ) return false;
			if ( c >= 'A' && c <= 'Z' ) c += 'a' - 'A';
			else if ( c == '\\' || c == ':' ) c = '/';
		}
		visit( std::string_view( name, nameLength ), LE32( h + 24 ), LE32( h + 16 ) );
		pos += recordSize;
	}
	return pos == bytes;
}

} // namespace fntech3::install
#endif
