/*
===========================================================================
Copyright (C) 2026-2027 fnTech3 contributors

Pure C11 caller coverage for code/qcommon/profile.h.
===========================================================================
*/

#include "profile.h"

#include <string.h>

uint64_t ProfileTest_C_EmitNestedSpans( uint64_t frameId, uint32_t viewId, uint32_t batchId ) {
	comProfileToken_t parentTok;
	comProfileToken_t childTok;
	int64_t enqueueNs;
	uint64_t parentId;

	Com_ProfileSetFrameId( frameId );
	Com_ProfileSetThreadViewId( viewId );
	enqueueNs = Com_ProfileNowNs();

	Com_ProfileBeginFast( &parentTok, COM_PROF_CAT_RENDER_FRONT, "c_caller.parent", "c11",
		0u, batchId, 0u, enqueueNs, COM_PROF_FLAG_LOAD_STAGE );
	parentId = Com_ProfileCurrentSpanId();

	Com_ProfileBeginFast( &childTok, COM_PROF_CAT_RENDER_BACK, "c_caller.child", "upload",
		viewId, batchId + 1u, parentId, enqueueNs, COM_PROF_FLAG_GPU_UPLOAD );
	Com_ProfileEndFast( &childTok, 16u, 65536u, 1200, 350, COM_PROF_OUTCOME_OK );

	Com_ProfileEndFast( &parentTok, 1u, 1024u, 0, 100, COM_PROF_OUTCOME_OK );
	Com_ProfileSetThreadViewId( 0u );
	return parentId;
}

int ProfileTest_C_CheckImportTable( void ) {
	const comProfileImport_t *imp = Com_ProfileGetImportTable();
	comProfileToken_t tok;

	if ( !imp || imp->apiVersion != COM_PROFILE_API_VERSION || !imp->enabledFlag ||
		!imp->NowNs || !imp->Begin || !imp->End || !imp->RecordSpan ||
		!imp->SetThreadViewId || !imp->CurrentSpanId || !imp->GetLoadId ) {
		return 0;
	}

	if ( *imp->enabledFlag != 0u ) {
		imp->Begin( &tok, COM_PROF_CAT_RENDER_BACK, "c_import.span", "dll_sim",
			3u, 7u, 0u, imp->NowNs(), COM_PROF_FLAG_GPU_WAIT );
		imp->End( &tok, 4u, 2048u, 500, 50, COM_PROF_OUTCOME_OK );
	}
	return 1;
}
