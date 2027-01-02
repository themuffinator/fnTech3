"""Source and build-wiring contract checks for JOB-01 high-resolution span tracer."""
from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


class ProfileTracerSourceTests(unittest.TestCase):
    def test_profile_sources_wired_in_all_build_systems(self) -> None:
        meson = read("meson.build")
        cmake = read("CMakeLists.txt")
        makefile = read("Makefile")

        self.assertIn("'code/qcommon/profile.cpp'", meson)
        self.assertIn("fntech3_profile_tracer_tests", meson)
        self.assertIn("fntech3_profile_tracer_source", meson)
        self.assertIn("AUX_SOURCE_DIRECTORY(code/qcommon QCOMMON_SRCS)", cmake)
        self.assertIn("fntech3_profile_tracer_tests", cmake)
        self.assertIn("fntech3_profile_tracer_source", cmake)
        self.assertIn("$(B)/client/profile.o", makefile)
        self.assertIn("$(B)/ded/profile.o", makefile)

    def test_renderer_import_table_and_version_contract(self) -> None:
        public = read("code/renderercommon/tr_public.h")
        cl_main = read("code/client/cl_main.cpp")

        self.assertIn("#define\tREF_API_VERSION\t\t38", public)
        self.assertIn("const struct comProfileImport_s *Profile;", public)
        self.assertIn("rimp.Profile = Com_ProfileGetImportTable();", cl_main)

        for renderer in ("renderer", "renderervk"):
            local = read(f"code/{renderer}/tr_local.h")
            self.assertIn('#include "../renderercommon/tr_profile_spans.h"', local)

    def test_engine_lifecycle_and_error_unwind_wired(self) -> None:
        common = read("code/qcommon/common.c")
        self.assertIn("Com_ProfileInit();", common)
        self.assertIn("Com_ProfileShutdown();", common)
        self.assertIn("Com_ProfileSyncCvars();", common)
        self.assertIn("Com_ProfileResetThreadStack();", common)
        self.assertIn('"engine.frame.pacing_sleep"', common)
        self.assertIn('"engine.frame.cpu"', common)
        self.assertIn('"server.packet_event"', common)

    def test_critical_path_spans_present_across_subsystems(self) -> None:
        expected = (
            ("code/qcommon/files.c", '"fs.read_file"'),
            ("code/qcommon/files.c", '"fs.read_pak"'),
            ("code/qcommon/files.c", '"fs.read_temp_stream"'),
            ("code/qcommon/cm_load.c", '"load.cm.map"'),
            ("code/qcommon/cm_load.c", '"load.cm.patches"'),
            ("code/server/sv_init.cpp", '"load.server.spawn"'),
            ("code/server/sv_main.cpp", '"server.bot_frame"'),
            ("code/server/sv_main.cpp", '"server.game_run_frame"'),
            ("code/server/sv_snapshot.cpp", '"server.snapshot.visibility"'),
            ("code/server/sv_snapshot.cpp", '"server.snapshot.serialize"'),
            ("code/server/sv_snapshot.cpp", '"server.snapshot.transmit"'),
            ("code/client/cl_main.cpp", '"client.frame.screen"'),
            ("code/client/cl_main.cpp", '"client.frame.audio"'),
            ("code/client/cl_scrn.cpp", '"client.screen.draw_field"'),
            ("code/client/cl_cgame.cpp", '"load.client.cgame_init"'),
            ("code/client/cl_avi.cpp", '"capture.avi.write_video"'),
            ("code/client/cl_avi.cpp", '"capture.avi.write_audio"'),
            ("code/client/audio/openal/AudioSystemBackend.inl", '"audio.update"'),
            ("code/client/audio/openal/AudioSystemShared.inl", '"audio.trace.environment"'),
            ("code/client/audio/openal/AudioSystemShared.inl", '"audio.trace.occlusion"'),
            ("code/client/audio/codecs/snd_codec.cpp", '"load.audio.decode"'),
            ("code/renderer/tr_main.c", '"render.sort_draw_surfs"'),
            ("code/renderer/tr_backend.c", '"render.glx.present"'),
            ("code/renderer/tr_image.c", '"render.glx.upload_image"'),
            ("code/renderer/tr_image.c", '"load.render.image_decode"'),
            ("code/renderer/tr_bsp.c", '"load.render.world_map"'),
            ("code/renderer/tr_bsp.c", '"load.render.stitch_patches"'),
            ("code/renderer/tr_shader.c", '"load.render.shader_scan"'),
            ("code/renderer/tr_init.c", '"capture.screenshot.readback"'),
            ("code/renderer/tr_init.c", '"capture.avi.readback"'),
            ("code/rendererglx/glx_material.cpp", '"load.render.glx_precache_programs"'),
            ("code/renderervk/tr_main.c", '"render.sort_draw_surfs"'),
            ("code/renderervk/vk.c", '"render.vk.upload_image"'),
            ("code/renderervk/vk.c", '"render.vk.acquire"'),
            ("code/renderervk/vk.c", '"render.vk.wait_fence"'),
            ("code/renderervk/vk.c", '"render.vk.present"'),
            ("code/renderervk/vk.c", '"load.render.vk_warm_pipelines"'),
            ("code/renderervk/tr_image.c", '"load.render.image_decode"'),
            ("code/renderervk/tr_bsp.c", '"load.render.world_map"'),
            ("code/renderervk/tr_init.c", '"capture.screenshot.readback"'),
            ("code/renderervk/tr_init.c", '"capture.avi.readback"'),
            ("code/renderervk/rt/rt_backend.c", '"load.render.rt_build_world"'),
            ("code/renderervk/rt/rt_backend.c", '"load.render.rt_ensure_pipelines"'),
        )
        for rel, token in expected:
            self.assertIn(token, read(rel), f"{rel} missing {token}")


if __name__ == "__main__":
    unittest.main()
