// Exercise the engine's actual botlib against in-memory files and tracked imports.
#include "../code/qcommon/q_shared.h"
#include "../code/qcommon/game_manager.h"
#include "l_script.h"
#include "l_precomp.h"
#include "l_struct.h"
#include "l_libvar.h"
#include "aasfile.h"
#include "botlib.h"
#include "be_aas.h"
#include "be_aas_def.h"
#include "be_ai_goal.h"
#include "be_ai_move.h"
#include "be_ai_weap.h"
#include "be_ai_weight.h"

#include <cstdarg>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

extern "C" {
void QDECL Com_Printf(const char *, ...) {}
void QDECL Com_Error(errorParm_t, const char *format, ...)
{
	va_list args;
	va_start(args, format);
	std::vfprintf(stderr, format, args);
	va_end(args);
	std::abort();
}
const char *Cvar_VariableString(const char *) { return ""; }
char *FS_BuildOSPath(const char *, const char *, const char *) { return nullptr; }
FILE *Sys_FOpen(const char *, const char *) { return nullptr; }
}

namespace {

#define CHECK(expr) do { if (!(expr)) { \
	std::fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
	std::exit(1); \
} } while (false)

std::set<void *> zone;
std::vector<void *> hunk;
std::map<std::string, std::string> files;
std::string *current;
size_t pos;
botlib_export_t *lib;

int Open(const char *name, fileHandle_t *handle, fsMode_t mode)
{
	CHECK(!current);
	*handle = 0;
	if (mode == FS_READ && files.find(name) == files.end()) return -1;
	current = &files[name];
	if (mode == FS_WRITE) current->clear();
	pos = 0;
	*handle = 1;
	return static_cast<int>(current->size());
}

int Read(void *out, int length, fileHandle_t handle)
{
	CHECK(handle == 1 && current && length >= 0 && pos <= current->size());
	const int n = static_cast<int>(current->copy(static_cast<char *>(out), length, pos));
	pos += n;
	return n;
}

int Write(const void *data, int length, fileHandle_t handle)
{
	CHECK(handle == 1 && current && length >= 0);
	current->replace(pos, length, static_cast<const char *>(data), length);
	pos += length;
	return length;
}

int weaponErrors;

void QDECL Print(int type, const char *format, ...)
{
	if (type == PRT_MESSAGE) return;
	if (type == PRT_ERROR && std::strstr(format, "weapon number")) ++weaponErrors;
	va_list args;
	va_start(args, format);
	std::vfprintf(stderr, format, args);
	va_end(args);
}

void Setup()
{
	botlib_import_t imports = {};
	imports.Print = Print;
	imports.PointContents = [](vec3_t) { return 0; };
	imports.Trace = [](bsp_trace_t *trace, vec3_t, vec3_t, vec3_t, vec3_t end, int, int) {
		*trace = {};
		trace->fraction = 1;
		trace->ent = ENTITYNUM_NONE;
		VectorCopy(end, trace->endpos);
	};
	imports.EntityTrace = imports.Trace;
	imports.GetMemory = [](int bytes) {
		CHECK(bytes > 0);
		void *p = std::malloc(bytes);
		CHECK(p && zone.insert(p).second);
		return p;
	};
	imports.FreeMemory = [](void *p) {
		CHECK(zone.erase(p) == 1);
		std::free(p);
	};
	imports.HunkAlloc = [](int bytes) {
		CHECK(bytes > 0);
		hunk.push_back(std::calloc(1, bytes));
		CHECK(hunk.back());
		return hunk.back();
	};
	imports.FS_FOpenFile = Open;
	imports.FS_Read = Read;
	imports.FS_Write = Write;
	imports.FS_Seek = [](fileHandle_t handle, long offset, fsOrigin_t origin) {
		CHECK(handle == 1 && current && origin == FS_SEEK_SET);
		if (offset < 0 || static_cast<size_t>(offset) > current->size()) return -1;
		pos = offset;
		return 0;
	};
	imports.FS_FCloseFile = [](fileHandle_t handle) {
		CHECK(handle == 1 && current);
		current = nullptr;
	};
	imports.BSPEntityData = []() -> char * {
		static char entities[] = R"(
			{ "classname" "worldspawn" }
			{ "classname" "test" "origin" "32 0 100" }
		)";
		return entities;
	};
	lib = GetBotLibAPI(BOTLIB_API_VERSION, &imports);
	CHECK(lib);
	files["botfiles/weapons.c"] = R"(
		projectileinfo { name "shot" }
		weaponinfo { number 1 name "test" projectile "shot" }
		weaponinfo { number 2 name "other" projectile "shot" }
	)";
	files["botfiles/items.c"] = R"(iteminfo "test" { name "Test" modelindex 1 })";
	files["botfiles/weights.c"] = R"(weight "test" switch(255) { default: return 5; })";
	files["botfiles/chat.c"] = R"(chat "test" { type "hello" { "hello"; } })";
	for (const char *name : {"syn.c", "rnd.c", "match.c", "rchat.c"})
		files[std::string("botfiles/") + name] = "\n";
	lib->BotLibVarSet("maxclients", "2");
	lib->BotLibVarSet("maxentities", "4");
	lib->BotLibVarSet("max_messages", "1");
	lib->BotLibVarSet("max_levelitems", "8");
	lib->BotLibVarSet("max_aaslinks", "128");
	CHECK(lib->BotLibSetup() == BLERR_NOERROR);
	CHECK(reinterpret_cast<uintptr_t>(aasworld.entities) % alignof(aas_entity_t) == 0);
}

void TestInputs()
{
	const auto &ea = lib->ea;
	vec3_t dir = {1, 0, 0};
	ea.EA_Move(1, dir, 600);
	ea.EA_SelectWeapon(1, 5);
	ea.EA_Attack(1);
	bot_input_t input = {};
	for (int client : {-1, 2, INT_MAX})
	{
		ea.EA_Attack(client);
		ea.EA_Move(client, dir, 100);
		ea.EA_SelectWeapon(client, 9);
		ea.EA_ResetInput(client);
		input.weapon = 11;
		ea.EA_GetInput(client, 1, &input);
		CHECK(!input.actionflags && !input.weapon && !input.thinktime);
	}
	ea.EA_GetInput(1, 0.5f, &input);
	CHECK(input.weapon == 5 && input.speed == 400 && input.dir[0] == 1 && input.actionflags == ACTION_ATTACK);
}

void TestWeapons()
{
	const auto &ai = lib->ai;
	const int ws = ai.BotAllocWeaponState();
	int inventory[256] = {};
	weaponinfo_t info = {};
	info.number = -1;
	ai.BotGetWeaponInfo(ws, 0, &info);
	const int expected = Com_GameIsQuakeLive() ? 0 : 1;
	CHECK(info.number == -1 && weaponErrors == expected);
	ai.BotGetWeaponInfo(ws, 32, &info);
	CHECK(info.number == -1 && weaponErrors == expected + 1);
	files["botfiles/choice.c"] = R"(
		weight "test" switch(4) {
			case 10: return 2;
			case 20: return 12;
			default: return 0;
		}
		weight "other" return 6;
	)";
	CHECK(ai.BotLoadWeaponWeights(ws, "choice.c") == BLERR_NOERROR);
	CHECK(!ai.BotChooseBestFightWeapon(ws, nullptr));
	auto choose = [&](int value) {
		inventory[4] = value;
		return ai.BotChooseBestFightWeapon(ws, inventory);
	};
	CHECK(choose(9) == 2);
	CHECK(choose(10) == (Com_GameIsQuakeLive() ? 1 : 2));
	CHECK(choose(15) == 1 && choose(19) == 1);
	CHECK(choose(20) == 2);
	ai.BotResetWeaponState(ws);
	CHECK(choose(9) == 2);
	files["botfiles/tie.c"] = R"(weight "test" return 1; weight "other" return 1;)";
	CHECK(ai.BotLoadWeaponWeights(ws, "tie.c") == BLERR_NOERROR && choose(0) == 1);
	files["botfiles/none.c"] = R"(weight "test" return 0;)";
	CHECK(ai.BotLoadWeaponWeights(ws, "none.c") == BLERR_NOERROR && choose(0) == 0);
	ai.BotFreeWeaponState(ws);

	if (!Com_GameIsQuakeLive()) return;
	// A nested upper branch has deterministic weight even for item choice.
	// The lower branch still consumes one draw from the shared RNG.
	files["botfiles/nested.c"] = R"(weight "test" switch(4) {
		case 10: return 1;
		case 20: switch(5) { default: return balance(10,7,7); }
		default: return 3;
	})";
	auto *config = ReadWeightConfig("nested.c");
	CHECK(config);
	inventory[4] = 15;
	std::srand(91);
	std::rand();
	const int next = std::rand();
	std::srand(91);
	CHECK(FuzzyWeightUndecided(inventory, config, 0) == 10);
	CHECK(std::rand() == next);
	FreeWeightConfig(config);
}

void TestResources()
{
	const auto &ai = lib->ai;
	int inventory[256] = {};
	const int ws = ai.BotAllocWeaponState();
	const int gs = ai.BotAllocGoalState(1);
	weaponinfo_t info = {};
	ai.BotGetWeaponInfo(ws, 1, &info);
	CHECK(info.valid && info.number == 1);
	CHECK(ai.BotLoadWeaponWeights(ws, "weights.c") == BLERR_NOERROR);
	CHECK(ai.BotChooseBestFightWeapon(ws, inventory) == 1);
	CHECK(ai.BotLoadItemWeights(gs, "weights.c") == BLERR_NOERROR);
	const size_t loaded = zone.size();
	CHECK(ai.BotLoadItemWeights(gs, "weights.c") == BLERR_NOERROR);
	CHECK(zone.size() == loaded);
	lib->BotLibVarSet("bot_reloadcharacters", "1");
	ai.BotFreeItemWeights(gs);
	ai.BotFreeItemWeights(gs);
	CHECK(ai.BotChooseBestFightWeapon(ws, inventory) == 1);
	CHECK(ai.BotLoadItemWeights(gs, "weights.c") == BLERR_NOERROR);
	lib->BotLibVarSet("bot_reloadcharacters", "0");
	ai.BotFreeGoalState(gs);
	CHECK(ai.BotLoadWeaponWeights(ws, "missing.c") == BLERR_CANNOTLOADWEAPONWEIGHTS);
	CHECK(ai.BotChooseBestFightWeapon(ws, inventory) == 0);
	for (const char *invalid : {
		R"(weight "bad" switch(256) { default: return 3; })",
		R"(weight "valid" return 2; weight "bad" switch(0) { case 0: bogus })",
		R"(weight "incomplete" { return 3; )"})
	{
		files["botfiles/bad.c"] = invalid;
		const size_t before = zone.size();
		CHECK(ai.BotLoadWeaponWeights(ws, "bad.c") == BLERR_CANNOTLOADWEAPONWEIGHTS);
		CHECK(zone.size() == before);
	}
	ai.BotFreeWeaponState(ws);

	for (int i = 1; i <= MAX_CLIENTS; ++i) CHECK(ai.BotAllocChatState() == i);
	CHECK(!ai.BotAllocChatState());
	CHECK(!ai.BotNumInitialChats(1, "hello"));
	CHECK(ai.BotLoadChatFile(1, "chat.c", "test") == BLERR_NOERROR);
	CHECK(ai.BotLoadChatFile(2, "chat.c", "test") == BLERR_NOERROR);
	lib->BotLibVarSet("bot_reloadcharacters", "1");
	CHECK(ai.BotLoadChatFile(1, "chat.c", "test") == BLERR_NOERROR);
	CHECK(ai.BotNumInitialChats(2, "hello") == 1);
	ai.BotFreeChatState(2);
	lib->BotLibVarSet("bot_reloadcharacters", "0");
	CHECK(ai.BotLoadChatFile(1, "missing.c", "test") == BLERR_CANNOTLOADICHAT);
	CHECK(!ai.BotNumInitialChats(1, "hello"));
	CHECK(ai.BotLoadChatFile(1, "chat.c", "test") == BLERR_NOERROR);
	CHECK(ai.BotNumInitialChats(1, "hello") == 1);
	ai.BotQueueConsoleMessage(MAX_CLIENTS, CMS_CHAT, "last slot");
	CHECK(ai.BotNumConsoleMessages(MAX_CLIENTS) == 1);
}

// Two leaves in a single cluster. The only path from area 1 to 2 is a walk.
struct Map
{
	aas_header_t header;
	aas_plane_t planes[2];
	aas_area_t areas[3];
	aas_areasettings_t settings[3];
	aas_reachability_t reach[3];
	aas_node_t nodes[2];
	aas_portal_t portals[1];
	int index[1];
	aas_cluster_t clusters[2];

	void Build()
	{
		header.ident = LittleLong(AASID);
		header.version = LittleLong(AASVERSION_OLD);
		auto lump = [&](int id, const auto &array) {
			const int offset = static_cast<int>(reinterpret_cast<const char *>(&array) -
				reinterpret_cast<const char *>(this));
			header.lumps[id] = {LittleLong(offset), LittleLong(static_cast<int>(sizeof(array)))};
		};
		lump(AASLUMP_PLANES, planes);
		lump(AASLUMP_AREAS, areas);
		lump(AASLUMP_AREASETTINGS, settings);
		lump(AASLUMP_REACHABILITY, reach);
		lump(AASLUMP_NODES, nodes);
		lump(AASLUMP_PORTALS, portals);
		lump(AASLUMP_PORTALINDEX, index);
		lump(AASLUMP_CLUSTERS, clusters);
		float one = 1;
		planes[0].normal[0] = LittleFloat(one);
		nodes[1].children[0] = LittleLong(-1);
		nodes[1].children[1] = LittleLong(-2);
		for (int i = 1; i <= 2; ++i)
		{
			areas[i].areanum = LittleLong(i);
			settings[i].presencetype = LittleLong(PRESENCE_NORMAL | PRESENCE_CROUCH);
			settings[i].cluster = LittleLong(1);
			settings[i].clusterareanum = LittleLong(i - 1);
			settings[i].firstreachablearea = LittleLong(i);
			settings[i].numreachableareas = LittleLong(1);
			reach[i].areanum = LittleLong(3 - i);
			reach[i].traveltype = LittleLong(TRAVEL_WALK);
			reach[i].traveltime = LittleShort(10);
		}
		clusters[1] = {LittleLong(2), LittleLong(2), 0, 0};
	}

	std::string Bytes() const { return {reinterpret_cast<const char *>(this), sizeof(*this)}; }
};

void TestMap()
{
	Map map = {};
	map.Build();
	files["maps/test.aas"] = map.Bytes();
	CHECK(lib->BotLibLoadMap("test") == BLERR_NOERROR);
	CHECK(lib->BotLibStartFrame(1) == BLERR_NOERROR && AAS_Initialized());
}

void TestGoals()
{
	const auto &ai = lib->ai;
	const int gs = ai.BotAllocGoalState(0);
	CHECK(ai.BotLoadItemWeights(gs, "weights.c") == BLERR_NOERROR);
	int inventory[256] = {};
	vec3_t origin = {32, 0, 0};
	auto &player = aasworld.entities[0].i;
	auto &item = aasworld.entities[2].i;
	item.valid = qtrue;
	item.type = 2;
	item.modelindex = 1;
	VectorCopy(origin, item.origin);
	VectorCopy(origin, item.lastvisorigin);
	ai.BotUpdateEntityItems();
	bot_goal_t pickup = {};
	CHECK(ai.BotGetLevelItemGoal(-1, "Test", &pickup) > 0 && pickup.areanum == 1);
	CHECK(pickup.entitynum == 2 && !(pickup.flags & GFL_DROPPED));
	auto choose = [&]() { return ai.BotChooseLTGItem(gs, origin, inventory, TFL_DEFAULT); };
	auto nearby = [&](float limit, bot_goal_t *goal = nullptr) {
		return ai.BotChooseNBGItem(gs, origin, inventory, TFL_DEFAULT, goal, limit);
	};
	player.health = player.maxHealth = 100;
	item.itemType = 4;
	item.itemQuantity = 25;
	if (!Com_GameIsQuakeLive())
	{
		CHECK(choose()); // Quake III uses only the supplied weight and avoid timer.
		ai.BotFreeGoalState(gs);
		return;
	}
	CHECK(!choose());
	item.itemQuantity = 100;
	CHECK(choose() && ai.BotAvoidGoalTime(gs, pickup.number) == 1);
	bot_qlgoal_t top = {};
	CHECK(BotGetQLGoal(gs, 0, &top) && top.extra.priority && !top.extra.nextthink);
	struct { bot_goal_t base; int guard; } small = {{}, 42};
	CHECK(ai.BotGetTopGoal(gs, &small.base) && small.base.number == pickup.number && small.guard == 42);
	top.extra.nextthink = 17.5f;
	BotPushQLGoal(gs, &top);
	ai.BotPushGoal(gs, &pickup);
	CHECK(BotGetQLGoal(gs, 0, &top) && !top.extra.priority && !top.extra.nextthink);
	CHECK(BotGetQLGoal(gs, 1, &top) && top.extra.priority && top.extra.nextthink == 17.5f);
	ai.BotEmptyGoalStack(gs);
	CHECK(!BotGetQLGoal(gs, 0, &top));

	item.itemType = 1;
	item.itemTag = 3;
	CHECK(!choose()); // Weapons honor the active avoid timer.
	ai.BotResetAvoidGoals(gs);
	player.ammoFull[3] = 1;
	CHECK(!choose());
	item.itemType = 2;
	CHECK(!choose());
	item.itemTag = 16;
	CHECK(!choose());
	item.itemTag = 3;
	player.ammoFull[3] = 0;
	item.nextthink = AAS_Time() + 2;
	CHECK(!choose());
	item.nextthink = AAS_Time() + 0.5f;
	CHECK(choose() && !nearby(50));
	CHECK(BotGetQLGoal(gs, 0, &top) && top.extra.nextthink == item.nextthink);
	item.nextthink = 0;
	CHECK(!nearby(1) && nearby(2));
	CHECK(BotGetQLGoal(gs, 0, &top) && !top.extra.priority && !top.extra.nextthink);
	bot_goal_t destination = pickup;
	destination.entitynum = 3;
	aasworld.entities[3].i.itemType = 3;
	aasworld.entities[3].i.itemQuantity = 25;
	CHECK(nearby(1, &destination));
	ai.BotEmptyGoalStack(gs);
	item.itemType = 5;
	CHECK(!choose());
	player.trainingClear = 1;
	CHECK(choose());
	CHECK(BotGetQLGoal(gs, 0, &top) && top.extra.priority && ai.BotAvoidGoalTime(gs, pickup.number) == 1);
	item.itemType = 8;
	item.nextthink = AAS_Time() + 60;
	CHECK(choose());
	player.carriesFlag = 1;
	CHECK(!choose());
	ai.BotFreeGoalState(gs);
}

void TestMovement()
{
	const auto &ai = lib->ai;
	const int ms = ai.BotAllocMoveState();
	bot_initmove_t init = {};
	init.origin[0] = 32;
	init.presencetype = PRESENCE_NORMAL;
	init.or_moveflags = MFL_ONGROUND;
	init.thinktime = 0.1f;
	ai.BotInitMoveState(ms, &init);
	bot_goal_t goal = {};
	goal.areanum = 1;
	goal.origin[0] = 82;
	bot_moveresult_t move = {};
	auto walk = [&]() {
		ai.BotMoveToGoal(&move, ms, &goal, TFL_DEFAULT);
		return !move.failure && move.traveltype == TRAVEL_WALK;
	};
	CHECK(walk());
	bot_input_t input = {};
	lib->ea.EA_GetInput(0, 0.1f, &input);
	CHECK(input.dir[0] == 1 && input.speed == 200);
	goal.areanum = 2;
	CHECK(walk());
	vec3_t target = {};
	CHECK(ai.BotMovementViewTarget(ms, &goal, TFL_DEFAULT, 8, target) && target[0] == 24);
	vec3_t hazard = {16, 0, 0};
	ai.BotAddAvoidSpot(ms, hazard, 4, AVOID_ALWAYS);
	CHECK(!walk() && move.failure && (move.flags & MOVERESULT_BLOCKEDBYAVOIDSPOT));
	ai.BotAddAvoidSpot(ms, nullptr, 0, AVOID_CLEAR);
	CHECK(walk());
	CHECK(AAS_EnableRoutingArea(2, 0));
	CHECK(!walk() && move.failure);
	CHECK(!AAS_EnableRoutingArea(2, 1));
	CHECK(walk());
	goal.areanum = INT_MAX;
	CHECK(!walk() && move.failure);
	CHECK(!ai.BotMovementViewTarget(ms, &goal, TFL_DEFAULT, 8, target));
	CHECK(!ai.BotPredictVisiblePosition(init.origin, 1, &goal, TFL_DEFAULT, target));
	// An airborne bot can recover the launch from the recently crossed pad.
	ai.BotResetMoveState(ms);
	init.or_moveflags = 0;
	init.velocity[2] = 320;
	ai.BotInitMoveState(ms, &init);
	goal.areanum = 2;
	aasworld.areasettings[1].contents |= AREACONTENTS_JUMPPAD;
	aasworld.reachability[1].traveltype = TRAVEL_JUMPPAD;
	ai.BotMoveToGoal(&move, ms, &goal, TFL_DEFAULT);
	CHECK(!move.failure && move.traveltype == TRAVEL_JUMPPAD);
	ai.BotFreeMoveState(ms);
}

void Shutdown()
{
	CHECK(lib->BotLibShutdown() == BLERR_NOERROR);
	CHECK(!current);
	CHECK(zone.empty());
	for (void *p : hunk) std::free(p);
	hunk.clear();
}

} // namespace

int main(int argc, char **argv)
{
	CHECK(argc == 2);
	const auto *profile = Com_GameManagerFindProfile(argv[1]);
	CHECK(profile && Com_ActivateGameProfile(profile->id));
	Setup();
	TestInputs();
	TestWeapons();
	TestResources();
	TestMap();
	TestGoals();
	if (Com_GameIsQuakeLive()) TestMovement();
	Shutdown();
	return 0;
}
