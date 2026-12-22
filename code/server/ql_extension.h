/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QL_EXTENSION_H
#define QL_EXTENSION_H

#include <stdint.h>

/* Experimental Linux dedicated server ABI. All calls are on the engine thread.
 * Event data belongs to the host and expires when on_event returns. */
#define QL_EXTENSION_ABI 1u
#define QL_EXT_MAP_START   (1u << 0)
#define QL_EXT_MAP_END     (1u << 1)
#define QL_EXT_FRAME       (1u << 2)
#define QL_EXT_BEGIN       (1u << 3)
#define QL_EXT_DROP        (1u << 4)
#define QL_EXT_OPERATOR    (1u << 5)
#define QL_EXT_EVENTS      (QL_EXT_MAP_START | QL_EXT_MAP_END | QL_EXT_FRAME | \
                            QL_EXT_BEGIN | QL_EXT_DROP | QL_EXT_OPERATOR)

typedef struct {
	uint32_t size;
	uint32_t type;
	int32_t server_time;
	int32_t slot;     /* -1 unless a player slot is meaningful */
	const char *text; /* map name or explicit operator arguments, otherwise empty */
} qlExtensionEvent;

typedef struct {
	uint32_t size;
	uint32_t abi;
	uint32_t events;
	void (*log)(const char *);
} qlExtensionHost;

typedef struct {
	uint32_t size;
	uint32_t abi;
	uint32_t subscriptions;
	int (*start)(const qlExtensionHost *);
	int (*on_event)(const qlExtensionEvent *); /* nonzero to stay loaded */
	void (*stop)(void);
} qlExtension;

typedef const qlExtension *(*qlGetExtension)(uint32_t abi);

#ifdef __cplusplus
extern "C" {
#endif
const qlExtension *QL_GetExtension(uint32_t abi);
#ifdef __cplusplus
}
#endif
#endif
