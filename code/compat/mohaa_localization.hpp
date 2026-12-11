/* Copyright (C) 2026 fnTech3 contributors. GPL-2.0-or-later. */
#ifndef FNTECH3_COMPAT_MOHAA_LOCALIZATION_HPP
#define FNTECH3_COMPAT_MOHAA_LOCALIZATION_HPP

/* Medal of Honor: Allied Assault 1.00 string localization table
 * (`global/localization*.txt`, served through game import 6, client-game
 * import 8, view prints, and engine menus).
 *
 * File grammar: `{ "Reference Name" "Localized Name" }` blocks separated by
 * whitespace and `//` or `/* ... *\/` comments. Duplicate reference strings
 * keep the first entry loaded.
 *
 * Matching rules (reference observation from OpenMoHAA win_localization.cpp,
 * written anew with bounds checks and unsigned character classification):
 *   - Leading and trailing ASCII control bytes (< 0x20) are preserved
 *     verbatim around the translated core.
 *   - Runs of ASCII whitespace compare equal to any other whitespace run.
 *   - Entries containing up to two `&&&` placeholders in both reference and
 *     localized strings capture the variable slices between fixed segments and
 *     substitute them in order into the localized template.
 *   - Results that would exceed the static output buffer return the input
 *     unchanged rather than truncating.
 */

#include <array>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fntech3::mohaa {

class LocalizationTable {
public:
	static constexpr std::size_t kBufferCount = 8;
	static constexpr std::size_t kMaxOutputBytes = 1024;

	void Clear() {
		plainEntries_.clear();
		exactIndex_.clear();
		patternEntries_.clear();
		seenRefs_.clear();
	}

	std::size_t EntryCount() const {
		return plainEntries_.size() + patternEntries_.size();
	}

	/* Parse one localization file's text and append any unseen entries. */
	void Parse( std::string_view text ) {
		std::size_t pos = 0;
		auto nextToken = [&]( std::string &out ) -> bool {
			out.clear();
			while ( pos < text.size() ) {
				const unsigned char ch = static_cast<unsigned char>( text[pos] );
				if ( std::isspace( ch ) ) {
					pos++;
					continue;
				}
				if ( ch == '/' && pos + 1 < text.size() && text[pos + 1] == '/' ) {
					pos += 2;
					while ( pos < text.size() && text[pos] != '\n' ) {
						pos++;
					}
					continue;
				}
				if ( ch == '/' && pos + 1 < text.size() && text[pos + 1] == '*' ) {
					pos += 2;
					while ( pos + 1 < text.size() && !( text[pos] == '*' && text[pos + 1] == '/' ) ) {
						pos++;
					}
					pos = ( pos + 1 < text.size() ) ? pos + 2 : text.size();
					continue;
				}
				break;
			}
			if ( pos >= text.size() ) {
				return false;
			}
			if ( text[pos] == '"' ) {
				pos++;
				const std::size_t start = pos;
				while ( pos < text.size() && text[pos] != '"' ) {
					pos++;
				}
				out.assign( text.substr( start, pos - start ) );
				if ( pos < text.size() ) {
					pos++;
				}
				return true;
			}
			if ( text[pos] == '{' || text[pos] == '}' ) {
				out.push_back( text[pos++] );
				return true;
			}
			const std::size_t start = pos;
			while ( pos < text.size() ) {
				const unsigned char ch = static_cast<unsigned char>( text[pos] );
				if ( std::isspace( ch ) || ch == '{' || ch == '}' || ch == '"' ) {
					break;
				}
				if ( ch == '/' && pos + 1 < text.size()
					&& ( text[pos + 1] == '/' || text[pos + 1] == '*' ) ) {
					break;
				}
				pos++;
			}
			out.assign( text.substr( start, pos - start ) );
			return true;
		};

		std::string tok;
		while ( nextToken( tok ) ) {
			if ( tok != "{" ) {
				continue;
			}
			std::string refName;
			std::string locName;
			if ( !nextToken( refName ) ) {
				break;
			}
			if ( refName == "}" ) {
				continue;
			}
			if ( !nextToken( locName ) ) {
				break;
			}
			if ( locName == "}" ) {
				continue;
			}

			/* Advance to closing brace to recover from malformed extra tokens. */
			std::string close;
			while ( nextToken( close ) && close != "}" ) {
			}

			AddEntry( std::move( refName ), std::move( locName ) );
		}
	}

	const char *ConvertString( const char *input ) const {
		if ( !input || !input[0] || EntryCount() == 0 ) {
			return input;
		}

		const std::size_t totalLen = std::strlen( input );
		std::size_t prefixLen = 0;
		while ( prefixLen < totalLen && static_cast<unsigned char>( input[prefixLen] ) < ' ' ) {
			prefixLen++;
		}
		std::size_t end = totalLen;
		while ( end > prefixLen && static_cast<unsigned char>( input[end - 1] ) < ' ' ) {
			end--;
		}
		if ( end <= prefixLen ) {
			return input;
		}

		const std::string_view prefix( input, prefixLen );
		const std::string_view core( input + prefixLen, end - prefixLen );
		const std::string_view suffix( input + end, totalLen - end );

		/* 1. O(1) exact lookup among plain entries. */
		if ( !exactIndex_.empty() ) {
			const auto it = exactIndex_.find( std::string( core ) );
			if ( it != exactIndex_.end() ) {
				return FormatPlain( input, prefix, plainEntries_[it->second].loc, suffix );
			}
		}

		/* 2. Whitespace-normalized lookup among plain entries. */
		for ( const PlainEntry &entry : plainEntries_ ) {
			if ( SpaceEqual( core, entry.ref ) ) {
				return FormatPlain( input, prefix, entry.loc, suffix );
			}
		}

		/* 3. Placeholder (`&&&`) template matching. */
		for ( const PatternEntry &entry : patternEntries_ ) {
			const char *matched = MatchPattern( input, prefix, core, suffix, entry );
			if ( matched ) {
				return matched;
			}
		}

		return input;
	}

private:
	struct PlainEntry {
		std::string ref;
		std::string loc;
	};

	struct PatternEntry {
		int placeholders = 0; /* 1 or 2 */
		std::string refParts[3];
		std::string locParts[3];
	};

	static bool IsAsciiSpace( char ch ) {
		return std::isspace( static_cast<unsigned char>( ch ) ) != 0;
	}

	static bool SpaceEqual( std::string_view a, std::string_view b ) {
		std::size_t ia = 0, ib = 0;
		while ( ia < a.size() && ib < b.size() ) {
			if ( IsAsciiSpace( a[ia] ) && IsAsciiSpace( b[ib] ) ) {
				while ( ia < a.size() && IsAsciiSpace( a[ia] ) ) {
					ia++;
				}
				while ( ib < b.size() && IsAsciiSpace( b[ib] ) ) {
					ib++;
				}
				continue;
			}
			if ( a[ia] != b[ib] ) {
				return false;
			}
			ia++;
			ib++;
		}
		while ( ia < a.size() && IsAsciiSpace( a[ia] ) ) {
			ia++;
		}
		while ( ib < b.size() && IsAsciiSpace( b[ib] ) ) {
			ib++;
		}
		return ia == a.size() && ib == b.size();
	}

	/* Match `prefix` against the start of `text` with whitespace normalization;
	 * returns the consumed length in `text`, or npos on mismatch. */
	static std::size_t MatchPrefix( std::string_view text, std::string_view prefix ) {
		std::size_t it = 0, ip = 0;
		while ( ip < prefix.size() ) {
			if ( it >= text.size() ) {
				return std::string_view::npos;
			}
			if ( IsAsciiSpace( text[it] ) && IsAsciiSpace( prefix[ip] ) ) {
				while ( it < text.size() && IsAsciiSpace( text[it] ) ) {
					it++;
				}
				while ( ip < prefix.size() && IsAsciiSpace( prefix[ip] ) ) {
					ip++;
				}
				continue;
			}
			if ( text[it] != prefix[ip] ) {
				return std::string_view::npos;
			}
			it++;
			ip++;
		}
		return it;
	}

	/* Match `suffix` against the end of `text` with whitespace normalization;
	 * returns the start offset of the suffix inside `text`, or npos on mismatch. */
	static std::size_t MatchSuffix( std::string_view text, std::string_view suffix ) {
		if ( suffix.empty() ) {
			return text.size();
		}
		std::size_t it = text.size();
		std::size_t is = suffix.size();
		while ( is > 0 ) {
			if ( it == 0 ) {
				return std::string_view::npos;
			}
			if ( IsAsciiSpace( text[it - 1] ) && IsAsciiSpace( suffix[is - 1] ) ) {
				while ( it > 0 && IsAsciiSpace( text[it - 1] ) ) {
					it--;
				}
				while ( is > 0 && IsAsciiSpace( suffix[is - 1] ) ) {
					is--;
				}
				continue;
			}
			if ( text[it - 1] != suffix[is - 1] ) {
				return std::string_view::npos;
			}
			it--;
			is--;
		}
		return it;
	}

	static int SplitPlaceholders( std::string_view s, std::string ( &parts )[3] ) {
		const std::size_t first = s.find( "&&&" );
		if ( first == std::string_view::npos ) {
			return 0;
		}
		parts[0].assign( s.substr( 0, first ) );
		const std::size_t afterFirst = first + 3;
		const std::size_t second = s.find( "&&&", afterFirst );
		if ( second == std::string_view::npos ) {
			parts[1].assign( s.substr( afterFirst ) );
			parts[2].clear();
			return 1;
		}
		parts[1].assign( s.substr( afterFirst, second - afterFirst ) );
		parts[2].assign( s.substr( second + 3 ) );
		return 2;
	}

	void AddEntry( std::string refName, std::string locName ) {
		if ( refName.empty() ) {
			return;
		}
		if ( seenRefs_.find( refName ) != seenRefs_.end() ) {
			return;
		}
		seenRefs_.emplace( refName, true );

		PatternEntry pat;
		const int refCount = SplitPlaceholders( refName, pat.refParts );
		const int locCount = SplitPlaceholders( locName, pat.locParts );
		if ( refCount > 0 && refCount == locCount ) {
			pat.placeholders = refCount;
			patternEntries_.push_back( std::move( pat ) );
			return;
		}

		const std::size_t idx = plainEntries_.size();
		exactIndex_.emplace( refName, idx );
		plainEntries_.push_back( PlainEntry{ std::move( refName ), std::move( locName ) } );
	}

	char *NextBuffer() const {
		char *buf = buffers_[nextBuffer_ % kBufferCount].data();
		nextBuffer_ = ( nextBuffer_ + 1 ) % kBufferCount;
		return buf;
	}

	static bool AppendSlice( char *buf, std::size_t &used, std::string_view slice ) {
		if ( slice.size() >= kMaxOutputBytes || used + slice.size() >= kMaxOutputBytes ) {
			return false;
		}
		if ( !slice.empty() ) {
			std::memcpy( buf + used, slice.data(), slice.size() );
			used += slice.size();
		}
		return true;
	}

	const char *FormatPlain( const char *fallback, std::string_view prefix,
		std::string_view body, std::string_view suffix ) const {
		if ( prefix.size() + body.size() + suffix.size() >= kMaxOutputBytes ) {
			return fallback;
		}
		char *buf = NextBuffer();
		std::size_t used = 0;
		if ( !AppendSlice( buf, used, prefix )
			|| !AppendSlice( buf, used, body )
			|| !AppendSlice( buf, used, suffix ) ) {
			return fallback;
		}
		buf[used] = '\0';
		return buf;
	}

	const char *MatchPattern( const char *fallback, std::string_view prefix,
		std::string_view core, std::string_view suffix, const PatternEntry &entry ) const {
		const std::size_t afterRef0 = MatchPrefix( core, entry.refParts[0] );
		if ( afterRef0 == std::string_view::npos ) {
			return nullptr;
		}

		std::string_view arg1;
		std::string_view arg2;
		if ( entry.placeholders == 1 ) {
			const std::size_t tailPos = MatchSuffix( core.substr( afterRef0 ), entry.refParts[1] );
			if ( tailPos == std::string_view::npos ) {
				return nullptr;
			}
			arg1 = core.substr( afterRef0, tailPos );
		} else {
			const std::string_view rest = core.substr( afterRef0 );
			const std::size_t tailPos = MatchSuffix( rest, entry.refParts[2] );
			if ( tailPos == std::string_view::npos ) {
				return nullptr;
			}
			const std::string_view middle = rest.substr( 0, tailPos );
			const std::size_t sepPos = middle.find( entry.refParts[1] );
			if ( sepPos == std::string_view::npos ) {
				return nullptr;
			}
			arg1 = middle.substr( 0, sepPos );
			arg2 = middle.substr( sepPos + entry.refParts[1].size() );
		}

		char *buf = NextBuffer();
		std::size_t used = 0;
		if ( !AppendSlice( buf, used, prefix )
			|| !AppendSlice( buf, used, entry.locParts[0] )
			|| !AppendSlice( buf, used, arg1 )
			|| !AppendSlice( buf, used, entry.locParts[1] ) ) {
			return fallback;
		}
		if ( entry.placeholders == 2 ) {
			if ( !AppendSlice( buf, used, arg2 )
				|| !AppendSlice( buf, used, entry.locParts[2] ) ) {
				return fallback;
			}
		}
		if ( !AppendSlice( buf, used, suffix ) ) {
			return fallback;
		}
		buf[used] = '\0';
		return buf;
	}

	std::vector<PlainEntry> plainEntries_;
	std::unordered_map<std::string, std::size_t> exactIndex_;
	std::vector<PatternEntry> patternEntries_;
	std::unordered_map<std::string, bool> seenRefs_;

	mutable std::array<std::array<char, kMaxOutputBytes>, kBufferCount> buffers_{};
	mutable std::size_t nextBuffer_ = 0;
};

} // namespace fntech3::mohaa

#endif
