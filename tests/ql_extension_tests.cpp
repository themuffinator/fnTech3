// SPDX-License-Identifier: GPL-2.0-or-later
#include "../code/server/ql_extension_host.hpp"

#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using namespace fnql::extensions;

static std::string events;
static void Log(const char *text) {
	events += text;
	events += '\n';
}

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "Failed line %d\n", __LINE__); return 1; } } while (0)

int main(int argc, char **argv) {
	CHECK(argc == 2);
	qlExtension api{sizeof(api), QL_EXTENSION_ABI, QL_EXT_FRAME,
		[](const qlExtensionHost *) { return 1; },
		[](const qlExtensionEvent *) { return 1; }, [] {}};
	CHECK(Compatible(&api));
	CHECK(!Compatible(nullptr));
	auto bad = api;
	bad.size--;
	CHECK(!Compatible(&bad));
	bad = api;
	bad.abi++;
	CHECK(!Compatible(&bad));
	bad = api;
	bad.subscriptions = 0x80000000u;
	CHECK(!Compatible(&bad));
	bad = api;
	bad.on_event = nullptr;
	CHECK(!Compatible(&bad));

	char temp[] = "./ql-ext-XXXXXX";
	CHECK(mkdtemp(temp));
	const auto dir = fs::canonical(temp);
	const auto file = dir / "libql_server_extension.so";
	Host server;
	CHECK(!server.load(nullptr, Log) && !server.load(temp, Log));
	CHECK(!server.load(dir.c_str(), Log));
	fs::create_symlink(fs::canonical(argv[1]), file);
	CHECK(!server.load(dir.c_str(), Log));
	fs::remove(file);
	fs::copy_file(argv[1], file);
	CHECK(chmod(file.c_str(), 0666) == 0);
	CHECK(!server.load(dir.c_str(), Log));
	CHECK(chmod(file.c_str(), 0600) == 0);
	CHECK(server.load(dir.c_str(), Log));
	server.dispatch(QL_EXT_MAP_START, 1, -1, "campgrounds");
	server.dispatch(QL_EXT_FRAME, 2);
	server.dispatch(QL_EXT_BEGIN, 3, 0);
	server.dispatch(QL_EXT_OPERATOR, 4, -1, "count");
	server.dispatch(QL_EXT_DROP, 5, 0);
	server.dispatch(QL_EXT_MAP_END, 6);
	server.unload();
	server.unload();
	CHECK(events == "recorder start\nrecorder map\nrecorder frame\nrecorder begin\n"
		"recorder command\nrecorder drop\nrecorder end\nrecorder stop\n");
	for (const char *request : {"fail", "slow"}) {
		CHECK(server.load(dir.c_str(), Log));
		server.dispatch(QL_EXT_OPERATOR, 1, -1, request);
		CHECK(!server.active());
		const auto before = events.size();
		server.dispatch(QL_EXT_FRAME, 2);
		CHECK(events.size() == before);
	}
	CHECK(events.find("exceeded 5 ms") != std::string::npos);
	fs::remove_all(dir);
	return 0;
}
