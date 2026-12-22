// SPDX-License-Identifier: GPL-2.0-or-later
#include "../code/platform/steam_linux_runtime.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;
using fnql::steam::linux_runtime::SelectApi;

namespace {
int failures;

void Check(bool ok, int line) {
	if (!ok) {
		std::cerr << "Linux Steam runtime check failed at line " << line << '\n';
		++failures;
	}
}
#define CHECK(test) Check((test), __LINE__)

template<typename Header>
void Image(const fs::path &path, int machine) {
	Header header{};
	std::memcpy(header.e_ident, ELFMAG, SELFMAG);
	header.e_ident[EI_CLASS] = sizeof(header) == sizeof(Elf64_Ehdr) ? ELFCLASS64 : ELFCLASS32;
	header.e_ident[EI_DATA] = ELFDATA2LSB;
	header.e_ident[EI_VERSION] = EV_CURRENT;
	header.e_version = EV_CURRENT;
	header.e_ehsize = sizeof(header);
	header.e_type = ET_DYN;
	header.e_machine = machine;
	std::ofstream file(path, std::ios::binary);
	file.write(reinterpret_cast<const char *>(&header), sizeof(header));
	CHECK(file.good());
}
}

int main() {
	char name[] = "./steam-runtime-XXXXXX";
	if (!mkdtemp(name)) return 2;
	const fs::path area = fs::canonical(name);
	const auto root = area / "Steam Library";
	fs::create_directories(root / "linux64");
	const auto x86 = root / "libsteam_api.so";
	const auto amd64 = root / "linux64/libsteam_api.so";
	Image<Elf32_Ehdr>(x86, EM_386);
	Image<Elf64_Ehdr>(amd64, EM_X86_64);
	char out[PATH_MAX]{};
#if defined(__i386__) || defined(__x86_64__)
	const auto &expected = sizeof(void *) == 8 ? amd64 : x86;
	const auto &wrong = sizeof(void *) == 8 ? x86 : amd64;
	CHECK(SelectApi(root.c_str(), "", out, sizeof(out)) && expected == out);
	CHECK(SelectApi(nullptr, expected.c_str(), out, sizeof(out)) && expected == out);
	CHECK(!SelectApi(root.c_str(), wrong.c_str(), out, sizeof(out)) && !*out);
	CHECK(!SelectApi(root.c_str(), "libsteam_api.so", out, sizeof(out)) && !*out);
	CHECK(!SelectApi(root.c_str(), "/nonexistent/libsteam_api.so", out, sizeof(out)));
	CHECK(!SelectApi(root.c_str(), "", out, expected.string().size()) && !*out);
	const auto outside = area / "operator.so";
	fs::rename(expected, outside);
	fs::create_symlink(outside, expected);
	CHECK(!SelectApi(root.c_str(), "", out, sizeof(out)));
	CHECK(SelectApi(root.c_str(), outside.c_str(), out, sizeof(out)));
	fs::remove(expected);
	std::ofstream(expected) << "short";
	CHECK(!SelectApi(root.c_str(), "", out, sizeof(out)));
	Image<Elf64_Ehdr>(expected, EM_AARCH64);
	CHECK(!SelectApi(root.c_str(), "", out, sizeof(out)));
	if (sizeof(void *) == 8) {
		fs::copy_file(outside, x86, fs::copy_options::overwrite_existing);
		CHECK(SelectApi(root.c_str(), "", out, sizeof(out)) && x86 == out);
	}
#else
	CHECK(!SelectApi(root.c_str(), "", out, sizeof(out)));
	CHECK(!SelectApi(root.c_str(), amd64.c_str(), out, sizeof(out)));
#endif
	fs::remove_all(area);
	return failures != 0;
}
