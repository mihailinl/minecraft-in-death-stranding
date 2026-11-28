// DSMC: Minecraft inside Death Stranding, ReShade add-on (DS side).
//   game.cpp       DS's camera and Sam, read from memory (the game's own script exports)
//   host.cpp       the link to the Minecraft mod: camera, Sam's feet, ground, input (WebSocket 127.0.0.1:25599)
//   compositor.cpp Minecraft's frames from /dev/shm into MCPassthrough.fx, composited against DS's depth
//   rawinput.cpp   build mode: mouse buttons and wheel to Minecraft, hidden from DS
// DSMC_Debug.fx draws calibration pins (F4 at Sam's feet): they must stay glued to the ground.
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include "compositor.h"
#include "game.h"
#include "guard.h"
#include "ground.h"
#include "host.h"
#include "physics.h"
#include "physground.h"
#include "solid.h"
#include "survey.h"
#include "tnt_bridge.h"
#include "ui.h"
#include "damage.h"
#include "mobs.h"
#include "watch.h"
#include "log.h"
#include "rawinput.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

using namespace reshade::api;

extern "C" __declspec(dllexport) const char *NAME = "DSMC";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Minecraft inside Death Stranding: camera link and compositor.";

namespace
{
	constexpr const char *kDebugEffect = "DSMC_Debug.fx";
	constexpr int kMaxPins = 4;
	constexpr int kMaxFlashes = 4;           // DS characters flashing red at once
	constexpr unsigned long long kFlashMs = 350; // Minecraft's hurt flash length
	constexpr float kPinHeight = 1.8f; // metres, Sam-sized

	bool g_resolved = false;
	char g_status[256] = "not resolved";
	game::Snapshot g_snap;
	uint64_t g_frame = 0;
	FILE *g_log = nullptr;

	// first person (build mode) wants a wider view than DS's third-person 45.75 degrees
	bool g_fovOverride = false; // DS recomputes the FOV every frame: a plain write flickers (see "Find FOV writer")
	float g_fovFirstPerson = 60.0f;
	float g_fovWritten = 0.0f, g_fovOriginal = 0.0f;
	int g_fovSticky = 0, g_fovReset = 0;

	// every feature that calls into the game runs under guard::run: a fault switches that feature off instead of
	// letting DS's crash handler end the game
	struct Feature
	{
		const char *name;
		bool broken;
	};
	Feature f_rays{"DS collision -> Minecraft ground", false}, f_solid{"Minecraft blocks solid for Sam", false},
		f_damage{"weapons and damage", false}, f_mobs{"mobs vs DS humans", false}, f_scan{"depth scan", false},
		f_probe{"physics probe / test box", false}, f_survey{"collision layer survey", false},
		f_tnt{"TNT bridge (DS cargo damage -> Minecraft TNT)", false};
	ULONGLONG g_readPausedUntil = 0;

	template <class F>
	void guarded(Feature &feature, F &&f)
	{
		if (!feature.broken && !guard::run(feature.name, f))
			feature.broken = true;
	}

	/// The camera read retries after a fault (pointers are briefly stale while the game loads)
	void read_snapshot()
	{
		if (GetTickCount64() < g_readPausedUntil)
		{
			g_snap.ok = false;
			return;
		}
		if (!guard::run("camera read", [] { game::read(g_snap); }))
		{
			g_snap.ok = false;
			g_readPausedUntil = GetTickCount64() + 2000;
		}
	}

	// physics probe (F10): rays down from Sam's head on three layers
	char g_physStatus[160] = "physics: not resolved";
	char g_probeText[3][200] = {};

	void physics_probe()
	{
		const uintptr_t slot = physics::thread_slot();
		logf("PHYS present thread game TLS slot = %llx", (unsigned long long)slot);
		if (!g_snap.ok)
			return;
		const double from[3] = {g_snap.sam.pos[0], g_snap.sam.pos[1], g_snap.sam.pos[2] + 1.8};
		const double to[3] = {g_snap.sam.pos[0], g_snap.sam.pos[1], g_snap.sam.pos[2] - 6.0};
		const uint32_t layers[3] = {physics::kLayerRayVsStatic, physics::kLayerPlayerMovementBlocker, physics::kLayerHumanoidRaycast};
		for (int i = 0; i < 3; ++i)
		{
			physics::Hit h;
			const bool called = physics::intersect_line(from, to, layers[i], nullptr, h);
			if (!called)
				std::snprintf(g_probeText[i], sizeof(g_probeText[i]), "layer %u: not called (TLS slot %llx, faults %d)", layers[i],
					(unsigned long long)slot, physics::faults());
			else if (!h.hit)
				std::snprintf(g_probeText[i], sizeof(g_probeText[i]), "layer %u: no hit", layers[i]);
			else
				std::snprintf(g_probeText[i], sizeof(g_probeText[i]),
					"layer %u: hit z %.3f (Sam feet %.3f, d %+.3f) n %.2f %.2f %.2f f %.3f entity %p", layers[i], h.pos[2],
					g_snap.sam.pos[2], h.pos[2] - g_snap.sam.pos[2], h.normal[0], h.normal[1], h.normal[2], h.f, h.entity);
			logf("PHYS %s", g_probeText[i]);
		}
	}

	struct Pin
	{
		double pos[3];
	};
	Pin g_pins[kMaxPins];
	int g_pinCount = 0;

	void log_snapshot(const char *tag)
	{
		const game::Snapshot &s = g_snap;
		if (!s.ok)
		{
			logf("%s snapshot invalid", tag);
			return;
		}
		const auto &c = s.cam.col;
		logf("%s cam %.3f %.3f %.3f | c0 %.4f %.4f %.4f | c1 %.4f %.4f %.4f | c2 %.4f %.4f %.4f | fov %.4f near %.4f far %.1f "
			 "aspect %.4f | sam %.3f %.3f %.3f | vtbl cam %llx node %llx sam %llx",
			tag, s.cam.pos[0], s.cam.pos[1], s.cam.pos[2], c[0][0], c[0][1], c[0][2], c[1][0], c[1][1], c[1][2], c[2][0], c[2][1], c[2][2],
			s.fov, s.near_plane, s.far_plane, s.view_aspect, s.sam.pos[0], s.sam.pos[1], s.sam.pos[2],
			(unsigned long long)s.cam_vtbl_rva, (unsigned long long)s.cam_node_vtbl_rva, (unsigned long long)s.sam_vtbl_rva);
	}

	// ---- calibration pins (vertical FOV, verified in gate 2) ----
	struct Projected
	{
		float u = 0, v = 0, depth = 0;
		bool visible = false;
	};

	Projected project(const double p[3], float aspect)
	{
		Projected r;
		const game::Snapshot &s = g_snap;
		const float d[3] = {float(p[0] - s.cam.pos[0]), float(p[1] - s.cam.pos[1]), float(p[2] - s.cam.pos[2])};
		auto dot = [&](const float *a) { return d[0] * a[0] + d[1] * a[1] + d[2] * a[2]; };
		const float x = dot(s.cam.col[0]), z = dot(s.cam.col[1]), y = dot(s.cam.col[2]);
		if (z < 0.05f)
			return r;
		const float t = std::tan(s.fov * 3.14159265f / 180.0f * 0.5f);
		r.u = 0.5f + 0.5f * x / (z * t * aspect);
		r.v = 0.5f - 0.5f * y / (z * t);
		r.depth = z;
		r.visible = true;
		return r;
	}

	void set_float4(effect_runtime *runtime, const char *name, float x, float y, float z, float w)
	{
		if (const effect_uniform_variable v = runtime->find_uniform_variable(kDebugEffect, name); v.handle != 0)
			runtime->set_uniform_value_float(v, x, y, z, w);
	}

	void drop_pin()
	{
		if (!g_snap.ok)
			return;
		const Pin pin = {{g_snap.sam.pos[0], g_snap.sam.pos[1], g_snap.sam.pos[2]}};
		if (g_pinCount < kMaxPins)
			g_pins[g_pinCount++] = pin;
		else
		{
			std::memmove(g_pins, g_pins + 1, sizeof(Pin) * (kMaxPins - 1));
			g_pins[kMaxPins - 1] = pin;
		}
		log_snapshot("PIN");
	}

	void on_begin_effects(effect_runtime *runtime, command_list *, resource_view, resource_view)
	{
		read_snapshot();
		uint32_t w = 0, h = 0;
		runtime->get_screenshot_width_and_height(&w, &h);
		const float aspect = h ? float(w) / float(h) : 16.0f / 9.0f;
		if (const effect_uniform_variable v = runtime->find_uniform_variable(kDebugEffect, "DsmcPlanes"); v.handle != 0)
			runtime->set_uniform_value_float(v, g_snap.near_plane, g_snap.far_plane);
		// Minecraft's aim target: the block that will be placed (holding a block) or the block the crosshair is on
		const host::Aim aim = host::aim();
		float mode = 0.0f;
		Projected corners[8];
		if (g_snap.ok && aim.valid && host::level_ready() && host::build_mode()) // the frame is a building tool
		{
			const int *b = aim.holding_block ? aim.place : aim.hit;
			const float y_off = host::y_offset();
			mode = aim.holding_block ? 1.0f : 2.0f;
			for (int i = 0; i < 8; ++i)
			{
				// Minecraft (x, y, z) -> DS (x, -z, y - yOffset)
				const double mx = b[0] + (i & 1), my = b[1] + ((i >> 1) & 1), mz = b[2] + ((i >> 2) & 1);
				const double ds[3] = {mx, -mz, my - y_off};
				corners[i] = project(ds, aspect);
				if (!corners[i].visible)
					mode = 0.0f;
			}
		}
		char name[32];
		for (int i = 0; i < 8; ++i)
		{
			std::snprintf(name, sizeof(name), "AimC%d", i);
			set_float4(runtime, name, corners[i].u, corners[i].v, corners[i].depth, corners[i].visible ? 1.0f : 0.0f);
		}
		if (const effect_uniform_variable v = runtime->find_uniform_variable(kDebugEffect, "AimMode"); v.handle != 0)
			runtime->set_uniform_value_float(v, host::inventory_open() ? 0.0f : mode);
		float cx = 0, cy = 0;
		host::cursor(cx, cy);
		set_float4(runtime, "Cursor", cx, cy, host::inventory_open() ? 1.0f : 0.0f, 0.0f);

		// Minecraft's red hurt flash on DS characters we just hit: their box on screen, tinted where DS's depth
		// says the character is (DSMC_Debug.fx), fading over kFlashMs
		damage::RecentHit hits[kMaxFlashes];
		const int nhits = g_snap.ok ? damage::recent_hits(hits, kMaxFlashes, kFlashMs) : 0;
		const ULONGLONG now = GetTickCount64();
		for (int i = 0; i < kMaxFlashes; ++i)
		{
			float rect[4] = {0, 0, 0, 0}, zr[4] = {0, 0, 0, 0};
			double p[3];
			if (i < nhits && damage::entity_position(hits[i].entity, p))
			{
				const double half = 0.45, height = hits[i].bt ? 2.5 : 1.9;
				float umin = 1e9f, vmin = 1e9f, umax = -1e9f, vmax = -1e9f, zmin = 1e9f, zmax = -1e9f;
				int seen = 0;
				for (int c = 0; c < 8; ++c)
				{
					const double corner[3] = {p[0] + ((c & 1) ? half : -half), p[1] + ((c & 2) ? half : -half), p[2] + ((c & 4) ? height : 0.0)};
					const Projected q = project(corner, aspect);
					if (!q.visible)
						continue;
					++seen;
					umin = std::min(umin, q.u);
					umax = std::max(umax, q.u);
					vmin = std::min(vmin, q.v);
					vmax = std::max(vmax, q.v);
					zmin = std::min(zmin, q.depth);
					zmax = std::max(zmax, q.depth);
				}
				if (seen > 0)
				{
					rect[0] = umin;
					rect[1] = vmin;
					rect[2] = umax;
					rect[3] = vmax;
					zr[0] = zmin;
					zr[1] = zmax;
					zr[2] = 1.0f - float(now - hits[i].tick) / float(kFlashMs);
				}
			}
			char name[32];
			std::snprintf(name, sizeof(name), "FlashRect%d", i);
			set_float4(runtime, name, rect[0], rect[1], rect[2], rect[3]);
			std::snprintf(name, sizeof(name), "FlashZ%d", i);
			set_float4(runtime, name, zr[0], zr[1], zr[2], 0.0f);
		}

		for (int i = 0; i < kMaxPins; ++i)
		{
			Projected base, top;
			if (g_snap.ok && i < g_pinCount)
			{
				const double up[3] = {g_pins[i].pos[0], g_pins[i].pos[1], g_pins[i].pos[2] + kPinHeight};
				base = project(g_pins[i].pos, aspect);
				top = project(up, aspect);
			}
			const float vis = base.visible && top.visible ? 1.0f : 0.0f;
			std::snprintf(name, sizeof(name), "PinV%d", i);
			set_float4(runtime, name, base.u, base.v, base.depth, vis);
			std::snprintf(name, sizeof(name), "TopV%d", i);
			set_float4(runtime, name, top.u, top.v, top.depth, vis);
		}
	}

	void on_finish_effects(effect_runtime *runtime, command_list *cmd_list, resource_view, resource_view)
	{
		if (g_resolved)
			guarded(f_scan, [&] { ground::on_finish_effects(runtime, cmd_list, g_snap); });
	}

	void on_destroy_runtime(effect_runtime *runtime)
	{
		ground::on_destroy(runtime);
	}

	void on_present(effect_runtime *runtime)
	{
		++g_frame;
		if (!g_resolved)
			return;
		static bool started = false;
		if (!started)
		{
			// threads are started here, not in DllMain (loader lock)
			started = true;
			rawinput::install();
			host::start();
		}
		read_snapshot(); // also when effects are toggled off
		// DS's clip planes turn its depth buffer into metres for the compositor: from DS's own camera every frame,
		// not only while the Minecraft link is up (without them DS's surfaces came out 25% too near)
		if (g_snap.ok && g_snap.near_plane > 0.0f && g_snap.far_plane > g_snap.near_plane)
			compositor::set_host_planes(g_snap.near_plane, g_snap.far_plane);
		uint32_t w = 0, h = 0;
		runtime->get_screenshot_width_and_height(&w, &h);
		host::frame(g_snap, int(w), int(h));
		guarded(f_rays, [] { physground::frame(g_snap); });
		guarded(f_solid, [] { solid::frame(g_snap); });
		guarded(f_damage, [] { damage::frame(g_snap); });
		guarded(f_mobs, [] { mobs::frame(g_snap); });
		guarded(f_tnt, [] { tnt_bridge::frame(g_snap); });
		guarded(f_survey, [] { survey::frame(g_snap); });
		guarded(f_scan, [&] { ground::on_present(runtime); });
		watch::poll();

		if (runtime->is_key_pressed(VK_F7))
			host::set_enabled(!host::enabled());
		if (runtime->is_key_pressed(VK_F6))
			host::set_build_mode(!host::build_mode());
		if (runtime->is_key_pressed('I') || (host::inventory_open() && runtime->is_key_pressed(VK_ESCAPE)))
			host::toggle_inventory();
		if (host::inventory_open())
		{
			// the inventory's clicks and wheel, from ReShade's input (ReShade: 0 left, 1 middle, 2 right;
			// Minecraft: 0 left, 1 right, 2 middle)
			const uint32_t reshade_button[3] = {0, 2, 1};
			for (int mc = 0; mc < 3; ++mc)
			{
				if (runtime->is_mouse_button_pressed(reshade_button[mc]))
					host::gui_button(mc, true);
				if (runtime->is_mouse_button_released(reshade_button[mc]))
					host::gui_button(mc, false);
			}
			uint32_t mx = 0, my = 0;
			int16_t wheel = 0;
			runtime->get_mouse_cursor_position(&mx, &my, &wheel);
			if (wheel != 0)
				host::gui_scroll(wheel > 0 ? 1 : -1);
		}
		if (runtime->is_key_pressed(VK_F5))
		{
			host::relevel();
			logf("relevel requested");
		}
		if (runtime->is_key_pressed(VK_F4))
			drop_pin();
		if (runtime->is_key_pressed(VK_F10))
			guarded(f_probe, [] { physics_probe(); });
		// first-person FOV: see whether DS keeps what we write or recomputes it every frame
		if (host::build_mode() && host::first_person_build() && g_fovOverride && g_snap.ok)
		{
			if (g_fovWritten != 0.0f)
				(std::fabs(g_snap.fov - g_fovWritten) < 0.01f ? g_fovSticky : g_fovReset)++;
			else
				g_fovOriginal = g_snap.fov; // DS's own FOV, put back when build mode ends
			if (game::write_fov(g_snap, g_fovFirstPerson))
				g_fovWritten = g_fovFirstPerson;
			static ULONGLONG next_fov_log = 0;
			if (GetTickCount64() >= next_fov_log)
			{
				next_fov_log = GetTickCount64() + 2000;
				logf("FOV write %.1f: read back unchanged %d times, reset by DS %d times (last read %.3f)", g_fovFirstPerson,
					g_fovSticky, g_fovReset, g_snap.fov);
			}
		}
		else if (g_fovWritten != 0.0f)
		{
			// in case DS doesn't recompute it: third person gets its own FOV back
			if (g_snap.ok && std::fabs(g_snap.fov - g_fovWritten) < 0.01f && g_fovOriginal > 1.0f)
				game::write_fov(g_snap, g_fovOriginal);
			g_fovWritten = 0.0f;
		}
		if (runtime->is_key_pressed(VK_F9))
		{
			g_pinCount = 0;
			logf("PINS cleared");
		}
		if (runtime->is_key_pressed(VK_END))
			log_snapshot("SHOT"); // End is ReShade's screenshot key in our ReShade.ini
		static ULONGLONG next = 0;
		if (GetTickCount64() >= next)
		{
			next = GetTickCount64() + 5000;
			log_snapshot("TICK");
		}
	}

	void feature_warning(const Feature &feature)
	{
		if (!feature.broken)
			return;
		ImGui::PushTextWrapPos();
		ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "%s is disabled after a fault. See Diagnostics.", feature.name);
		ImGui::PopTextWrapPos();
	}

	void on_overlay(effect_runtime *)
	{
		unsigned faults = 0;
		for (const Feature *f :
			{&f_rays, &f_solid, &f_damage, &f_mobs, &f_scan, &f_probe, &f_survey, &f_tnt})
			faults += f->broken ? 1u : 0u;
		if (faults)
			ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "%u feature fault(s); see Diagnostics.", faults);
		ImGui::SeparatorText("Minecraft connection");
		ImGui::Text("Link: %s", host::connected() ? "connected" : "waiting for Minecraft");
		bool on = host::enabled();
		if (ImGui::Checkbox("Passthrough", &on))
			host::set_enabled(on);
		ImGui::TextDisabled("F7 toggles passthrough");

		ImGui::SeparatorText("Building");
		bool build = host::build_mode();
		if (ImGui::Checkbox("Build mode", &build))
			host::set_build_mode(build);
		bool fp_build = host::first_person_build();
		if (ImGui::Checkbox("Build in first person", &fp_build))
			host::set_first_person_build(fp_build);
		if (ImGui::Button("Re-level"))
			host::relevel();
		ImGui::TextDisabled("F6 build mode | F5 re-level and rescan");

		ImGui::SeparatorText("Rendering");
		ui::overlay();
		ImGui::SeparatorText("First-person camera");
		ImGui::Checkbox("Wider FOV in first person", &g_fovOverride);
		ImGui::SetNextItemWidth(180);
		ImGui::SliderFloat("vertical deg", &g_fovFirstPerson, 40.0f, 90.0f, "%.0f");
		ImGui::TextWrapped("Gameplay controls are here. World, Combat and Diagnostics have their own tabs.");
	}

	void on_world_overlay(effect_runtime *)
	{
		feature_warning(f_rays);
		feature_warning(f_scan);
		feature_warning(f_solid);
		ImGui::SeparatorText("Death Stranding terrain in Minecraft");
		bool phys = physground::enabled();
		if (ImGui::Checkbox("Ground from DS collision", &phys))
			physground::set_enabled(phys);
		bool scan = ground::enabled();
		if (ImGui::Checkbox("Depth scan (fallback: sees grass and Sam)", &scan))
			ground::set_enabled(scan);

		ImGui::SeparatorText("Minecraft blocks in Death Stranding");
		bool solid_on = solid::enabled();
		if (ImGui::Checkbox("Minecraft blocks solid for Sam", &solid_on))
			solid::set_enabled(solid_on);

		if (ImGui::CollapsingHeader("World activity"))
		{
			const host::Stats st = host::stats();
			const ground::Stats gs = ground::stats();
			const physground::Stats ps = physground::stats();
			const solid::Stats ss = solid::stats();
			ImGui::Text("Height offset %.3f | camera updates %llu", st.y_offset, st.cams_sent);
			ImGui::Text("Depth scans %llu | last %.1f ms", gs.scans, gs.last_ms);
			ImGui::Text("Ground columns %d | object voxels %d", gs.ground_columns, gs.object_voxels);
			ImGui::Text("Collision rays %llu | sphere tests %llu | %.1f ms", ps.rays, ps.tests, ps.last_ms);
			ImGui::Text("Columns %d | solid voxels %d | misses %d | refused %d", ps.columns, ps.voxels, ps.misses, ps.refused);
			ImGui::Text("Block collision: %s | live %d | queued %d", ss.available ? "ready" : "unavailable", ss.live, ss.queued);
			ImGui::Text("Spawned %d | removed %d | failed %d", ss.spawned, ss.removed, ss.failed);
		}
	}

	void on_combat_overlay(effect_runtime *)
	{
		feature_warning(f_damage);
		feature_warning(f_mobs);
		ImGui::SeparatorText("Weapons and environmental damage");
		bool npcs = damage::hurt_npcs();
		if (ImGui::Checkbox("Minecraft weapons hurt DS (humans knocked out, BTs hurt)", &npcs))
			damage::set_hurt_npcs(npcs);
		bool samhurt = damage::hurt_sam();
		if (ImGui::Checkbox("Explosions/fire hurt Sam", &samhurt))
			damage::set_hurt_sam(samhurt);
		float enemyRadius = damage::tnt_enemy_radius();
		ImGui::SetNextItemWidth(180);
		if (ImGui::SliderFloat("TNT enemy radius (m)", &enemyRadius, 6.0f, 30.0f, "%.0f"))
			damage::set_tnt_enemy_radius(enemyRadius);
		ImGui::TextWrapped("Minimum radius for humans and BTs; larger Minecraft blasts retain their range. Sam's blast radius is unchanged.");

		ImGui::SeparatorText("Mob encounters");
		bool mobwar = mobs::enabled();
		if (ImGui::Checkbox("Minecraft mobs fight DS humans", &mobwar))
			mobs::set_enabled(mobwar);

		if (ImGui::CollapsingHeader("Combat activity"))
		{
			const damage::Stats ds = damage::stats();
			const mobs::Stats ms = mobs::stats();
			ImGui::Text("Hits: arrows %d | TNT %d | sword %d | finishers %d", ds.arrow_hits, ds.tnt_hits, ds.melee_hits, ds.finishers);
			ImGui::Text("Humans hit %d | died %d | Sam hits %d | burns %d", ds.knocked_out, ds.killed, ds.sam_hits, ds.burns);
			ImGui::Text("Humans tracked %d | mob hits %d", ms.humans, ms.mob_hits);
			ImGui::Text("Creeper hits %d | retaliations %d", ms.explosion_hits, ms.retaliations);
			ImGui::Text("TNT BT targets %d | damage posts %d", ds.tnt_bt_targets, ds.tnt_bt_posts);
			ImGui::Text("Last TNT engine blood damage %.1f (before boss defenses)", ds.tnt_bt_engine_damage);
			if (ds.bt_health_sample)
				ImGui::Text("Observed boss health %.1f -> %.1f", ds.bt_health_before, ds.bt_health_after);
			ImGui::TextWrapped("%s", damage::status());
		}
		if (ImGui::CollapsingHeader("TNT bridge details"))
		{
			feature_warning(f_tnt);
			tnt_bridge::overlay();
		}
	}

	void on_diagnostics_overlay(effect_runtime *)
	{
		ImGui::SeparatorText("Engine resolution and feature faults");
		ImGui::TextWrapped("%s", g_status);
		bool faulted = false;
		for (const Feature *f :
			{&f_rays, &f_solid, &f_damage, &f_mobs, &f_scan, &f_probe, &f_survey, &f_tnt})
			if (f->broken)
			{
				faulted = true;
				ImGui::TextWrapped("'%s' hit a fault and was switched off (see dsmc.log GUARD)", f->name);
			}
		if (!faulted)
			ImGui::TextDisabled("No guarded feature faults recorded.");

		ImGui::SeparatorText("Render and camera tracing");
		ui::diagnostics_overlay();
		ImGui::BeginDisabled(!g_snap.ok);
		if (ImGui::Button(watch::active() ? "watching..." : "Find FOV writer") && !watch::active())
			watch::start(g_snap.cam_node_ptr + 0x74, 3000);
		ImGui::EndDisabled();

		ImGui::SeparatorText("Physics tools");
		ImGui::TextWrapped("%s", g_physStatus);
		ImGui::BeginDisabled(!g_snap.ok);
		if (ImGui::Button("Physics probe (F10)"))
			guarded(f_probe, [] { physics_probe(); });
		if (ImGui::Button("Test box"))
			guarded(f_probe, [] { solid::spawn_test(g_snap); });
		ImGui::EndDisabled();
		for (const char *line : g_probeText)
			if (line[0])
				ImGui::TextWrapped("%s", line);
		if (ImGui::CollapsingHeader("Advanced collision layers"))
		{
			physics::Layers &ly = physics::layers();
			int ground = int(ly.ground), solid_layer = int(ly.solid);
			ImGui::SetNextItemWidth(100);
			if (ImGui::InputInt("ground ray layer", &ground) && ground > 0 && ground < 127)
				ly.ground = uint32_t(ground);
			ImGui::SetNextItemWidth(100);
			if (ImGui::InputInt("solid test layer", &solid_layer) && solid_layer > 0 && solid_layer < 127)
				ly.solid = uint32_t(solid_layer);
			survey::Row rows[survey::kLayers];
			const unsigned samples = survey::rows(rows);
			if (ImGui::TreeNode("survey", "Collision layers where Sam stands (%u samples)", samples))
			{
				for (const survey::Row &r : rows)
				{
					const unsigned rays = r.ok + r.above + r.below + r.miss;
					ImGui::TextWrapped("%3u %s: floor %.1f%% | above %u | below %u | none %u | chest solid %u/%u", r.layer, r.name,
						rays ? 100.0f * r.ok / rays : 0.0f, r.above, r.below, r.miss, r.chest_solid, r.chest_tests);
				}
				ImGui::TreePop();
			}
		}

		ImGui::SeparatorText("Live snapshot and pins");
		const game::Snapshot &s = g_snap;
		if (!s.ok)
		{
			ImGui::TextUnformatted("snapshot: invalid (menu / loading?)");
			return;
		}
		const auto &c = s.cam.col;
		ImGui::Text("cam  %.2f %.2f %.2f   fov %.2f  near %.2f  far %.0f", s.cam.pos[0], s.cam.pos[1], s.cam.pos[2], s.fov, s.near_plane,
			s.far_plane);
		ImGui::Text("fwd  %+.3f %+.3f %+.3f", c[1][0], c[1][1], c[1][2]);
		ImGui::Text("sam  %.2f %.2f %.2f", s.sam.pos[0], s.sam.pos[1], s.sam.pos[2]);
		ImGui::Text("pins %d   (F4 drop at Sam, F9 clear)", g_pinCount);
	}
}

void logf(const char *fmt, ...)
{
	if (g_log == nullptr)
		return;
	SYSTEMTIME t;
	GetLocalTime(&t);
	std::fprintf(g_log, "%02d:%02d:%02d.%03d f%llu ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, (unsigned long long)g_frame);
	va_list args;
	va_start(args, fmt);
	std::vfprintf(g_log, fmt, args);
	va_end(args);
	std::fputc('\n', g_log);
	std::fflush(g_log);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
	switch (reason)
	{
	case DLL_PROCESS_ATTACH:
		if (!reshade::register_addon(module))
			return FALSE;
		ui::install(); // DS's UI over Minecraft (one add-on per process does it)
		{
			wchar_t path[MAX_PATH];
			GetModuleFileNameW(nullptr, path, MAX_PATH);
			if (wchar_t *slash = wcsrchr(path, L'\\'))
				wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"dsmc.log");
			_wfopen_s(&g_log, path, L"a");
		}
		logf("---- DSMC loaded");
		guard::install();
		g_resolved = game::resolve(g_status, sizeof(g_status));
		logf("resolve: %s", g_status);
		physics::resolve(g_physStatus, sizeof(g_physStatus));
		logf("%s", g_physStatus);
		reshade::log::message(g_resolved ? reshade::log::level::info : reshade::log::level::error, g_status);
		compositor::try_register(module);
		reshade::register_event<reshade::addon_event::reshade_begin_effects>(on_begin_effects);
		reshade::register_event<reshade::addon_event::reshade_present>(on_present);
		reshade::register_event<reshade::addon_event::reshade_finish_effects>(on_finish_effects);
		reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_runtime);
		reshade::register_overlay("DSMC", on_overlay);
		reshade::register_overlay("World", on_world_overlay);
		reshade::register_overlay("Combat", on_combat_overlay);
		reshade::register_overlay("Diagnostics", on_diagnostics_overlay);
		break;
	case DLL_PROCESS_DETACH:
		if (reserved == nullptr) // FreeLibrary; on process exit the link thread is already gone, joining would hang
			host::stop();
		rawinput::uninstall();
		ui::uninstall();
		compositor::unregister(module);
		reshade::unregister_addon(module);
		if (g_log)
			std::fclose(g_log);
		break;
	}
	return TRUE;
}
