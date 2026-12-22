/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 fnTech3 contributors
 */
#include "../code/qcommon/q_shared.h"
#include "../code/qcommon/unzip.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static int allocations;
static int allocationBudget = -1;

void *S_Malloc(int bytes) {
	void *result;
	if (allocationBudget == 0) return NULL;
	if (allocationBudget > 0) --allocationBudget;
	result = calloc(1, bytes);
	if (result) ++allocations;
	return result;
}
void *Z_Malloc(int bytes) { return S_Malloc(bytes); }
void Z_Free(void *ptr) { if (ptr) { --allocations; free(ptr); } }
FILE *Sys_FOpen(const char *name, const char *mode) { return fopen(name, mode); }

static void Put16(FILE *file, unsigned value) {
	fputc(value & 255, file); fputc((value >> 8) & 255, file);
}
static void Put32(FILE *file, unsigned long value) {
	Put16(file, (unsigned)value); Put16(file, (unsigned)(value >> 16));
}

static void WriteArchive(const char *path, const byte *data, unsigned length, int method) {
	z_stream stream = {0};
	byte packed[200000];
	unsigned packedLength = length;
	unsigned crc = (unsigned)crc32(0, data, length);
	FILE *file;
	long directory, end;
	if (method == Z_DEFLATED) {
		assert(deflateInit2(&stream, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
		stream.next_in = (Bytef *)data; stream.avail_in = length;
		stream.next_out = packed; stream.avail_out = sizeof(packed);
		assert(deflate(&stream, Z_FINISH) == Z_STREAM_END);
		packedLength = (unsigned)stream.total_out;
		assert(deflateEnd(&stream) == Z_OK);
	} else {
		memcpy(packed, data, length);
	}
	file = fopen(path, "wb"); assert(file);
	Put32(file, 0x04034b50); Put16(file, 20); Put16(file, 0); Put16(file, method);
	Put32(file, 0); Put32(file, crc); Put32(file, packedLength); Put32(file, length);
	Put16(file, 9); Put16(file, 6); fwrite("asset.bin", 1, 9, file);
	Put16(file, 0x9494); Put16(file, 2); Put16(file, 0x8031);
	fwrite(packed, 1, packedLength, file);
	directory = ftell(file);
	Put32(file, 0x02014b50); Put16(file, 20); Put16(file, 20); Put16(file, 0); Put16(file, method);
	Put32(file, 0); Put32(file, crc); Put32(file, packedLength); Put32(file, length);
	Put16(file, 9); Put16(file, 0); Put16(file, 0); Put16(file, 0); Put16(file, 0);
	Put32(file, 0); Put32(file, 0); fwrite("asset.bin", 1, 9, file);
	end = ftell(file);
	Put32(file, 0x06054b50); Put16(file, 0); Put16(file, 0); Put16(file, 1); Put16(file, 1);
	Put32(file, end - directory); Put32(file, directory); Put16(file, 65535);
	/* An embedded signature is part of the comment, not an end record. */
	for (unsigned i = 0; i < 65480; ++i) fputc('x', file);
	Put32(file, 0x06054b50);
	for (unsigned i = 65484; i < 65535; ++i) fputc('x', file);
	assert(fclose(file) == 0);
}

/* Two stored entries whose first central-directory record carries an extra
 * field of 0x8000 bytes. A zip's 16-bit sizes are unsigned; the in-memory
 * header reader had loaded them through `short`, so this one read as
 * 0xffff8000 and stepping to the next record moved back 32 KiB instead of
 * forward. */
static void WriteWideExtraArchive(const char *path) {
	static const char *const names[2] = { "first.bin", "second.bin" };
	static const byte payload[2][4] = { { 1, 2, 3, 4 }, { 5, 6, 7, 8 } };
	long offsets[2], directory, end;
	unsigned i, extra;
	FILE *file = fopen(path, "wb");
	assert(file);
	for (i = 0; i < 2; ++i) {
		const unsigned crc = (unsigned)crc32(0, payload[i], 4);
		offsets[i] = ftell(file);
		Put32(file, 0x04034b50); Put16(file, 20); Put16(file, 0); Put16(file, 0);
		Put32(file, 0); Put32(file, crc); Put32(file, 4); Put32(file, 4);
		Put16(file, (unsigned)strlen(names[i])); Put16(file, 0);
		fwrite(names[i], 1, strlen(names[i]), file);
		fwrite(payload[i], 1, 4, file);
	}
	directory = ftell(file);
	for (i = 0; i < 2; ++i) {
		const unsigned crc = (unsigned)crc32(0, payload[i], 4);
		extra = i == 0 ? 0x8000u : 0u;
		Put32(file, 0x02014b50); Put16(file, 20); Put16(file, 20); Put16(file, 0); Put16(file, 0);
		Put32(file, 0); Put32(file, crc); Put32(file, 4); Put32(file, 4);
		Put16(file, (unsigned)strlen(names[i])); Put16(file, extra); Put16(file, 0);
		Put16(file, 0); Put16(file, 0); Put32(file, 0); Put32(file, (unsigned long)offsets[i]);
		fwrite(names[i], 1, strlen(names[i]), file);
		for (; extra; --extra) fputc(0, file);
	}
	end = ftell(file);
	Put32(file, 0x06054b50); Put16(file, 0); Put16(file, 0); Put16(file, 2); Put16(file, 2);
	Put32(file, end - directory); Put32(file, directory); Put16(file, 0);
	assert(fclose(file) == 0);
}

static void CheckWideExtraField(const char *path) {
	unzFile archive;
	unz_file_info info;
	char name[64];
	byte read[4];
	WriteWideExtraArchive(path);
	/* Paks with trailing bytes were readable before comment validation. */
	{
		FILE *file = fopen(path, "ab");
		assert(file && fputc('!', file) == '!' && !fclose(file));
	}
	archive = unzOpen(path); assert(archive);
	assert(unzGoToFirstFile(archive) == UNZ_OK);
	assert(unzGetCurrentFileInfo(archive, &info, name, sizeof(name), NULL, 0, NULL, 0) == UNZ_OK);
	assert(!strcmp(name, "first.bin") && info.size_file_extra == 0x8000u);
	assert(unzLocateFile(archive, "missing.bin", 2) == UNZ_END_OF_LIST_OF_FILE);
	assert(unzOpenCurrentFile(archive) == UNZ_OK);
	assert(unzReadCurrentFile(archive, read, 4) == 4 && read[0] == 1 && read[3] == 4);
	assert(unzCloseCurrentFile(archive) == UNZ_OK);
	assert(unzGoToNextFile(archive) == UNZ_OK);
	assert(unzGetCurrentFileInfo(archive, &info, name, sizeof(name), NULL, 0, NULL, 0) == UNZ_OK);
	assert(!strcmp(name, "second.bin"));
	assert(unzOpenCurrentFile(archive) == UNZ_OK);
	assert(unzReadCurrentFile(archive, read, sizeof(read)) == 4 && read[0] == 5 && read[3] == 8);
	assert(unzCloseCurrentFile(archive) == UNZ_OK);
	assert(unzGoToNextFile(archive) == UNZ_END_OF_LIST_OF_FILE);
	assert(unzLocateFile(archive, "SECOND.BIN", 2) == UNZ_OK);
	assert(unzClose(archive) == UNZ_OK && allocations == 0);
}

int main(int argc, char **argv) {
	byte data[163841], result[163842], packed[200000];
	unsigned i, state = 0xaff23119u;
	int method;
	assert(argc == 2);
	for (i = 0; i < sizeof(data); ++i) {
		state ^= state << 13; state ^= state >> 17; state ^= state << 5;
		data[i] = (byte)state;
	}
	for (method = 0; method <= Z_DEFLATED; method += Z_DEFLATED) {
		unzFile archive;
		unz_file_info info;
		int baseline, budget, total = 0, count;
		WriteArchive(argv[1], data, sizeof(data), method);
		archive = unzOpen(argv[1]); assert(archive);
		/* fnTech3 deliberately defers directory parsing until first selection. */
		assert(unzGoToFirstFile(archive) == UNZ_OK);
		assert(unzLocateFile(archive, "ASSET.BIN", 2) == UNZ_OK);
		assert(unzGetCurrentFileInfo(archive, &info, NULL, 0, NULL, 0, NULL, 0) == UNZ_OK);
		assert(info.uncompressed_size == sizeof(data));
		assert(info.crc == crc32(0, data, sizeof(data)));
		baseline = allocations;
		allocationBudget = 0;
		assert(!unzOpen(argv[1]) && !unzReOpen(argv[1], archive));
		assert(allocations == baseline);
		for (budget = 0; budget < (method ? 3 : 2); ++budget) {
			allocationBudget = budget;
			assert(unzOpenCurrentFile(archive) != UNZ_OK);
			assert(allocations == baseline);
			assert(unzReadCurrentFile(archive, result, 1) == UNZ_PARAMERROR);
		}
		allocationBudget = -1;
		assert(unzOpenCurrentFile(archive) == UNZ_OK);
		{
			byte extra[7] = {0};
			unzFile second;
			assert(unzReadCurrentFile(archive, result, 1) == 1);
			total = 1;
			assert(unzGetCurrentFileInfo(archive, &info, NULL, 0, NULL, 0, NULL, 0) == UNZ_OK);
			assert(info.uncompressed_size == sizeof(data));
			assert(unzGetCurrentFileInfo(archive, NULL, (char *)result + 1, 12, NULL, 0, NULL, 0) == UNZ_OK);
			assert(!strcmp((char *)result + 1, "asset.bin"));
			assert(unzGetGlobalComment(archive, NULL, 0) == 0);
			assert(unzGetGlobalComment(archive, NULL, 1) == UNZ_PARAMERROR);
			assert(unzGetGlobalComment(archive, (char *)result + 1, 65536) == 65535);
			assert(result[1] == 'x' && result[65481] == 'P' && result[65535] == 'x' && !result[65536]);
			assert(unzGetLocalExtrafield(archive, NULL, 0) == 6);
			assert(unzGetLocalExtrafield(archive, extra, 1) == 1 && extra[0] == 0x94 && !extra[1]);
			assert(unzGetLocalExtrafield(archive, extra + 1, 6) == 5);
			assert(extra[4] == 0x31 && extra[5] == 0x80 && !extra[6]);
			assert(!unzGetLocalExtrafield(archive, NULL, 0));
			second = unzReOpen(argv[1], archive);
			assert(second && unzOpenCurrentFile(second) == UNZ_OK);
			assert(unzReadCurrentFile(second, result + 1, 9) == 9 && !memcmp(result + 1, data, 9));
			assert(unzClose(second) == UNZ_OK && unztell(archive) == 1);
			if (!method) {
				assert(unzSeekStored(archive, sizeof(data)) == UNZ_OK && unzeof(archive));
				assert(unzSeekStored(archive, 70000) == UNZ_OK);
				assert(unzSeekStored(archive, sizeof(data) + 1) == UNZ_PARAMERROR);
				assert(unztell(archive) == 70000 && unzReadCurrentFile(archive, result + 1, 10) == 10);
				assert(!memcmp(result + 1, data + 70000, 10));
				assert(unzSeekStored(archive, 1) == UNZ_OK);
			} else {
				assert(unzSeekStored(archive, 2) == UNZ_PARAMERROR && unztell(archive) == 1);
			}
		}
		while ((count = unzReadCurrentFile(archive, result + total,
			(unsigned)(sizeof(data) - total > 317 ? 317 : sizeof(data) - total))) > 0) total += count;
		assert(count == 0 && total == sizeof(data));
		assert(!memcmp(result, data, sizeof(data)));
		assert(unztell(archive) == sizeof(data));
		assert(unzCloseCurrentFile(archive) == UNZ_OK && allocations == baseline);
		assert(unzSetCurrentFileInfoPosition(archive, ~0ul) == UNZ_BADZIPFILE);
		assert(unzOpenCurrentFile(archive) != UNZ_OK);
		assert(unzGoToFirstFile(archive) == UNZ_OK);
		if (!method) {
			/* Give both headers the same inconsistent uncompressed length. */
			FILE *bad;
			assert(unzClose(archive) == UNZ_OK && allocations == 0);
			bad = fopen(argv[1], "r+b"); assert(bad);
			assert(!fseek(bad, 22, SEEK_SET)); Put32(bad, sizeof(data) + 1);
			assert(!fseek(bad, 45 + sizeof(data) + 24, SEEK_SET)); Put32(bad, sizeof(data) + 1);
			assert(!fclose(bad));
			archive = unzOpen(argv[1]); assert(archive);
			assert(unzGoToFirstFile(archive) == UNZ_OK && unzOpenCurrentFile(archive) == UNZ_BADZIPFILE);
		}
		assert(unzClose(archive) == UNZ_OK && allocations == 0);
	}
	{
		uLongf packedLength = sizeof(packed);
		unsigned long outputLength;
		assert(compress2(packed, &packedLength, data, sizeof(data), 6) == Z_OK);
		outputLength = sizeof(result);
		assert(QZ_Uncompress(result, &outputLength, packed, packedLength) == Z_OK);
		assert(outputLength == sizeof(data) && !memcmp(result, data, sizeof(data)));
		outputLength = sizeof(data) - 1;
		assert(QZ_Uncompress(result, &outputLength, packed, packedLength) != Z_OK);
		for (i = 1; i <= 8; ++i) {
			outputLength = sizeof(result);
			assert(QZ_Uncompress(result, &outputLength, packed, packedLength - i) != Z_OK);
		}
		packed[packedLength - 1] ^= 1;
		outputLength = sizeof(result);
		assert(QZ_Uncompress(result, &outputLength, packed, packedLength) == Z_DATA_ERROR);
		assert(QZ_Uncompress(NULL, &outputLength, packed, packedLength) == Z_STREAM_ERROR);
		assert(allocations == 0);
	}
	CheckWideExtraField(argv[1]);
	assert(remove(argv[1]) == 0);
	return 0;
}
