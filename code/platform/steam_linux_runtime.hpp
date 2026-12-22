// Linux Quake Live Steam runtime selection. See docs/fnql/QLDS_EVIDENCE.md.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fnql::steam::linux_runtime {

// Reject a mismatched depot before dlopen. Never infer x86 from pointer width.
inline bool NativeLibrary(const char *path) {
#if defined(__x86_64__) && !defined(__ILP32__)
	using Header = Elf64_Ehdr;
	constexpr auto elfClass = ELFCLASS64;
	constexpr auto machine = EM_X86_64;
#elif defined(__i386__)
	using Header = Elf32_Ehdr;
	constexpr auto elfClass = ELFCLASS32;
	constexpr auto machine = EM_386;
#else
	(void)path;
	return false;
#endif
#if defined(__i386__) || (defined(__x86_64__) && !defined(__ILP32__))
	const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return false;
	struct stat info{};
	Header header{};
	const bool valid = fstat(fd, &info) == 0 && S_ISREG(info.st_mode)
		&& read(fd, &header, sizeof(header)) == static_cast<ssize_t>(sizeof(header));
	close(fd);
	return valid && std::memcmp(header.e_ident, ELFMAG, SELFMAG) == 0
		&& header.e_ident[EI_CLASS] == elfClass && header.e_ident[EI_DATA] == ELFDATA2LSB
		&& header.e_ident[EI_VERSION] == EV_CURRENT && header.e_version == EV_CURRENT
		&& header.e_ehsize == sizeof(header) && header.e_type == ET_DYN
		&& header.e_machine == machine;
#endif
}

inline bool SelectApi(const char *root, const char *configured, char *target, size_t capacity) {
	if (!target || !capacity) return false;
	target[0] = '\0';
	if (configured && *configured) {
		// An explicit operator override is authoritative, including on failure.
		if (*configured != '/' || std::strlen(configured) >= capacity
			|| !NativeLibrary(configured)) return false;
		std::strcpy(target, configured);
		return true;
	}
	char base[PATH_MAX];
	if (!root || *root != '/' || !realpath(root, base) || !std::strcmp(base, "/")) return false;
	const size_t length = std::strlen(base);
	const char *const names[] = {
#if defined(__x86_64__)
		"linux64/libsteam_api.so",
#endif
		"libsteam_api.so"
	};
	for (const char *name : names) {
		char candidate[PATH_MAX], resolved[PATH_MAX];
		const int count = std::snprintf(candidate, sizeof(candidate), "%s/%s", base, name);
		if (count < 0 || static_cast<size_t>(count) >= sizeof(candidate)
			|| !realpath(candidate, resolved) || std::strncmp(base, resolved, length)
			|| resolved[length] != '/' || std::strlen(resolved) >= capacity
			|| !NativeLibrary(resolved)) continue;
		std::strcpy(target, resolved);
		return true;
	}
	return false;
}

} // namespace fnql::steam::linux_runtime
