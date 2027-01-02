/*
===========================================================================
Copyright (C) 2026-2027 fnTech3 contributors

This file is part of fnTech3 source code.

Renderer-side zero-overhead wrappers over ri.Profile (code/qcommon/profile.h).
Safe when ri.Profile is NULL (unit fixtures) or tracing is disabled.
===========================================================================
*/

#ifndef FNTECH3_RENDERER_PROFILE_H
#define FNTECH3_RENDERER_PROFILE_H 1

#include "../qcommon/profile.h"

static ID_INLINE qboolean R_ProfileEnabled( void ) {
	return ( ri.Profile && ri.Profile->enabledFlag && *ri.Profile->enabledFlag != 0u )
		? qtrue : qfalse;
}

static ID_INLINE int64_t R_ProfileNowNs( void ) {
	return ( ri.Profile && ri.Profile->NowNs ) ? ri.Profile->NowNs() : 0;
}

static ID_INLINE void R_ProfileBegin( comProfileToken_t *token, comProfileCategory_t category,
	const char *name, const char *detail, uint32_t viewId, uint32_t batchId,
	uint64_t dependencySpanId, int64_t enqueueNs, uint32_t flags ) {
	if ( R_ProfileEnabled() && ri.Profile->Begin ) {
		ri.Profile->Begin( token, category, name, detail, viewId, batchId,
			dependencySpanId, enqueueNs, flags );
	} else if ( token ) {
		token->active = 0u;
	}
}

static ID_INLINE void R_ProfileEnd( comProfileToken_t *token, uint32_t itemCount,
	uint64_t byteCount, int64_t waitNs, int64_t commitNs, comProfileOutcome_t outcome ) {
	if ( token && token->active && ri.Profile && ri.Profile->End ) {
		ri.Profile->End( token, itemCount, byteCount, waitNs, commitNs, outcome );
	}
}

static ID_INLINE void R_ProfileSetViewId( uint32_t viewId ) {
	if ( R_ProfileEnabled() && ri.Profile->SetThreadViewId ) {
		ri.Profile->SetThreadViewId( viewId );
	}
}

#endif /* FNTECH3_RENDERER_PROFILE_H */
