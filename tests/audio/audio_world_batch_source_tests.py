#!/usr/bin/env python3
# ===========================================================================
# Copyright (C) 2026 fnTech3 contributors
#
# This file is part of fnTech3 and is distributed under the terms of the GNU
# General Public License, version 2 or (at your option) any later version.
# ===========================================================================
"""Source-contract checks for JOB-07 batched spatial audio world queries."""

from __future__ import annotations

import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def read_text(rel_path: str) -> str:
    return (ROOT / rel_path).read_text(encoding="utf-8", errors="replace")


class AudioWorldBatchSourceTests(unittest.TestCase):
    def test_producer_cvars_default_off_and_bounded(self) -> None:
        backend = read_text("code/client/audio/openal/AudioSystemBackend.inl")
        self.assertIn('s_jobAudioTraces = Cvar_Get( "s_jobAudioTraces", "0", CVAR_ARCHIVE_ND );', backend)
        self.assertIn('Cvar_CheckRange( s_jobAudioTraces, "0", "1", CV_INTEGER );', backend)
        self.assertIn('s_jobAudioMinRays = Cvar_Get( "s_jobAudioMinRays",', backend)
        self.assertIn('s_jobAudioGrain = Cvar_Get( "s_jobAudioGrain", "0", CVAR_ARCHIVE_ND );', backend)

    def test_batch_helper_uses_map_and_sound_scopes_and_stays_worker_pure(self) -> None:
        header = read_text("code/client/audio/shared/AudioWorldQueryBatch.h")
        self.assertIn("JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND", header)
        self.assertIn("Jobs_GetScopeSnapshot(", header)
        self.assertIn("Jobs_ScopeSnapshotValid(", header)
        self.assertIn("Jobs_ShouldCancel(", header)
        self.assertIn("Jobs_RunRangeSync(", header)
        self.assertIn("desc.pins[0] = req.worldPin;", header)
        # Worker header must never reach forbidden engine or OpenAL interfaces.
        for forbidden in (
            "Com_Error(",
            "Com_Printf(",
            "Cvar_Get(",
            "FS_ReadFile(",
            "Hunk_Alloc(",
            "Z_Malloc(",
            "alSource",
            "alListener",
            "alcMakeContextCurrent",
            "CM_BoxTrace(",
            "CM_PointContents(",
        ):
            self.assertNotIn(forbidden, header)

    def test_world_update_pins_readonly_map_joins_before_apply_and_checks_generations(self) -> None:
        world = read_text("code/client/audio/openal/AudioSystemWorld.inl")
        self.assertIn("CM_WorldTraceAcquire( &roWorld, &worldPin )", world)
        self.assertIn("CM_WorldTraceEnsureScratchPool( &roWorld, &scratchPool, nullptr )", world)
        self.assertIn("CM_WorldTraceRelease( &roWorld );", world)
        self.assertIn("awb::ExecuteBatch( cfg, req, out, &summary, &batchStats_ )", world)
        self.assertIn("currentGeneration != item.voiceGeneration", world)
        self.assertIn("if ( result.needsOwnerFallback != 0 )", world)
        # Release after batch join must happen before results publish and before ApplyVoice runs.
        exec_fn = world[world.index("void Q3SoundWorld::ExecuteBatchedWorldQueries("):]
        exec_fn = exec_fn[:exec_fn.index("\n}\n") + 3]
        batch_call = exec_fn.index("awb::ExecuteBatch(")
        post_batch_release = exec_fn.index("CM_WorldTraceRelease( &roWorld );", batch_call)
        self.assertLess(batch_call, post_batch_release)
        self.assertLess(
            post_batch_release,
            exec_fn.index("SetVoiceOcclusionTarget("),
        )

    def test_legacy_backend_unaffected(self) -> None:
        legacy = read_text("code/client/audio/legacy/snd_dma.cpp")
        self.assertNotIn("AudioWorldQueryBatch", legacy)
        self.assertNotIn("s_jobAudioTraces", legacy)
        self.assertNotIn("CM_WorldTraceAcquire", legacy)

    def test_build_systems_wire_job07_tests(self) -> None:
        meson = read_text("meson.build")
        cmake = read_text("CMakeLists.txt")
        self.assertIn("fntech3_audio_world_batch_tests", meson)
        self.assertIn("fntech3_audio_world_cm_tests", meson)
        self.assertIn("fntech3_audio_world_batch_source", meson)
        self.assertIn("fntech3_audio_world_batch_tests", cmake)
        self.assertIn("fntech3_audio_world_cm_tests", cmake)
        self.assertIn("fntech3_audio_world_batch_source", cmake)


if __name__ == "__main__":
    unittest.main()
