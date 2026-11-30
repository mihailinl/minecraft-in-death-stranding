#include "tnt_bridge.h"
#include "tnt_bridge_policy.h"
#include "block_cargo_registry.h"
#include "host.h"
#include "log.h"
#include "physics.h"
#include "havokbox.h"

namespace ground
{
	bool lookup(int x, int z, int &top, float &distance); // the cached walkable top of a scanned column
}
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <windows.h>
#include <intrin.h>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <map>
#include <set>

namespace tnt_bridge
{
	namespace
	{
		using tnt_bridge_policy::Sample;
		constexpr int kCount = 0x1E98;          // cargo record count and stride (same table as cargo_test.cpp and the probe)
		constexpr int kStride = 0x240;
		constexpr unsigned kSweepFrameDiv = 4;  // ~15 Hz at 60 fps
		constexpr unsigned long long kResumeGapMs = 3000; // a sampling gap this long voids the baselines

		unsigned g_frameDiv = 0;
		unsigned long long g_readyFrame = 0; // spawn follow-ups use every ready frame, not the damage sweep cadence
		unsigned g_settle = 0;
		ULONGLONG g_lastSweep = 0;
		uintptr_t g_manager = 0;
		int g_epoch = -1;

		struct Parcel
		{
			Sample sampled;            // last accepted sample; kept across a refused event so the drop stays pending
			ULONGLONG primed = 0;
			bool immediate = false;    // a close blast qualified it: it detonates at once when it primes
		};
		std::unordered_map<int, Parcel> g_parcels;
		tnt_bridge_policy::Throttle g_throttle;

		// One armed-detonation event: strip our block (or nothing, for direct summon priming) and light TNT there.
		struct Ignition
		{
			int x, y, z;
			ULONGLONG due = 0;
			int parcelIndex = -1;      // the armed block's helper row, when triggered by linked cargo
			bool staged = false;       // light the standard fuse (melee-class hit) instead of firing at once
		};
		std::deque<Ignition> g_ignitions;
		std::mutex g_ignitionMutex;

		// Blocks this bridge took out itself (strip before lighting, block removed when its parcel was picked
		// up). The link reports every block that leaves; these are ours, and their parcel must be kept.
		std::deque<std::pair<long long, ULONGLONG>> g_ownRemovals;
		std::mutex g_removalMutex;

		long long cell_key(int x, int y, int z)
		{
			return ((long long)(x & 0x1FFFFF) << 42) | ((long long)(y & 0x1FFFFF) << 21) | (long long)(z & 0x1FFFFF);
		}

		void note_own_removal(int x, int y, int z)
		{
			std::lock_guard<std::mutex> lock(g_removalMutex);
			const ULONGLONG now = GetTickCount64();
			while (!g_ownRemovals.empty() && g_ownRemovals.front().second < now)
				g_ownRemovals.pop_front();
			g_ownRemovals.emplace_back(cell_key(x, y, z), now + 3000);
		}

		bool consume_own_removal(int x, int y, int z)
		{
			std::lock_guard<std::mutex> lock(g_removalMutex);
			const ULONGLONG now = GetTickCount64();
			while (!g_ownRemovals.empty() && g_ownRemovals.front().second < now)
				g_ownRemovals.pop_front();
			const long long key = cell_key(x, y, z);
			for (auto it = g_ownRemovals.begin(); it != g_ownRemovals.end(); ++it)
				if (it->first == key)
				{
					g_ownRemovals.erase(it);
					return true;
				}
			return false;
		}

		// A player-placed TNT block: armed, standing until tripped. Its helper cargo spawns in DS at the same
		// coordinates and IS the damage receiver: a contents drop on the helper detonates the block, and the
		// helper is deleted afterwards. Creation/deletion use the same engine calls the cargo stress test
		// verified, under the same fingerprint guard and the same try-once rules.
		enum class HelperPhase
		{
			arm,     // just placed; baselines (exclude list) on the next guarded pass
			pending, // exclusion list taken; the creation call happens on the next guarded pass
			waiting, // creation queued; identifying the new record on later passes
			linked,  // helper identity known; it is the block's shot detector
			unsure,  // link failed/ambiguous: the block stays armed for clicks/near blasts only
			carried, // Sam picked the helper parcel up: block removed, parcel is his ordinary cargo now
			retired  // the block left while its helper was still being created: erased after the pass
		};
		struct ArmedCell
		{
			int x, y, z;
			const block_cargo::Definition *definition = nullptr;
			HelperPhase phase = HelperPhase::arm;
			bool gone = false;  // the block was removed while its helper creation was in flight
			int helper = -1;                                // helper row once identified
			uint32_t helperActor = 0;
			uintptr_t helperResource = 0;      // the Ceramics item the record held at link; never changes
			ULONGLONG queued = 0;
			bool diagLogged = false;           // the one "no helper yet" diagnostic was written
			uintptr_t bodySeen = 0;            // the body helper_body last resolved, and since when (realization settle)
			ULONGLONG bodySince = 0;
			ULONGLONG restSince = 0;           // put-down parcel: its body has been still since this tick
			double restPos[3] = {};
			bool labelLogged = false;          // first successful display-name swap logged and counted
			ULONGLONG labelRetryAt = 0;        // transient failures back off, never permanently abandon an owned helper
			unsigned labelAttempt = 0;         // failed label assert passes
			bool deleteAttempted = false;                   // deletion never retries
			bool physicsAttempted = false;
			uintptr_t entity = 0, body = 0;
			int originalMotion = 0;
			void *hitCube = nullptr; // owns a reference; weak hit owner must be detached before helper deletion
			bool placedByBridge = false;  // the block exists only because a put-down re-armed it: ours to remove
			ULONGLONG awaySince = 0;      // linked helper has been off its block centre since this tick
			ULONGLONG lostAt = 0;         // body/identity has been unresolvable since this tick
			unsigned relinkCount = 0;     // fresh helpers spawned for this same cell after a link loss
		};
		std::deque<ArmedCell> g_armed;
		std::unordered_map<int, double> g_armedContents; // helper row -> last contents sample
		std::unordered_set<int> g_helperRows;            // rows that must never chain-prime in the sweep
		struct DeleteWatch
		{
			int index;
			uint32_t actor;
			uintptr_t resource;   // whatever the record held when the deletion was issued
			uintptr_t sibling;    // its source/alias counterpart: a later item rewrite must not void the only watch
			ULONGLONG deadline;
		};
		std::deque<DeleteWatch> g_deletes; // deletion outcomes, attempted once each
		/// Every helper-type record present immediately before the one in-flight CreateBaggage call
		/// (row << 32 | actor). Only a record absent from this snapshot can be the new helper: taking it
		/// at arm time (and capping it) let a neighbour's fresh helper read as this cell's, which either
		/// left this cell's own parcel unpinned (ambiguous) or linked one record to two blocks.
		std::unordered_set<unsigned long long> g_preCreate;
		/// Pinned helpers of cells dropped by a context reset. They stay STATIC inside their block (a
		/// restored dynamic body is pushed out of the block's collision and settles on top of it) until
		/// the block is announced again and re-adopts the record, or the block is removed and the record
		/// is retired with it.
		struct Orphan
		{
			int row;
			uint32_t actor;
			uintptr_t resource; // canonical source item
			const block_cargo::Definition *definition;
			int x, y, z;
		};
		std::deque<Orphan> g_orphans;
		/// A CreateBaggage call whose record had not appeared when its cell stopped waiting (the 12 s
		/// identification timeout, or a context reset mid-flight). The record still arrives later; left
		/// unclaimed it stood beside its block as plain "Ceramics". It is linked (and named) to its block
		/// when that block still lacks a helper, otherwise deleted as surplus of our own create call.
		struct LateWatch
		{
			int x, y, z;
			const block_cargo::Definition *definition;
			std::unordered_set<unsigned long long> pre; // that call's pre-create snapshot
			ULONGLONG until;
			bool fromReset; // the cargo table may have been rebuilt: claim only at the centre, never delete
		};
		std::deque<LateWatch> g_late;
		constexpr size_t kMaxLate = 64;
		constexpr size_t kMaxOrphans = 4096;
		/// A TNT parcel loose with Sam after a pickup: tracked so a put-down re-arms it as a fresh
		/// armed block at that spot, and a detonation while loose can still remove the record itself.
		struct CarriedTnt
		{
			int row;
			uint32_t actor;
			uintptr_t resource;   // canonical source item of the alias pair
			const block_cargo::Definition *definition = nullptr;
			double pos[3] = {};   // last stable reading (jitter gate input)
			unsigned long long settledAt = 0; // when the current stable reading began; 0 = none
			int bx = 0, by = 0, bz = 0; // the block it was picked up from (its explosion ends this parcel)
		};
		std::vector<CarriedTnt> g_tntCarried;

		CarriedTnt *carried_tnt(int row)
		{
			for (CarriedTnt &t : g_tntCarried)
				if (t.row == row)
					return &t;
			return nullptr;
		}

		bool carried_tracked(int row)
		{
			return carried_tnt(row) != nullptr;
		}

		/// g_ignitionMutex HELD. A row some live cell, carried parcel or pending deletion already owns:
		/// it can never become another block's helper (one record linked to two blocks reads as a
		/// pickup from the second block, which removed that block and re-placed one elsewhere).
		bool row_claimed_locked(int row)
		{
			for (const ArmedCell &cell : g_armed)
				if (cell.helper == row && (cell.phase == HelperPhase::linked || cell.phase == HelperPhase::unsure))
					return true;
			for (const DeleteWatch &w : g_deletes)
				if (w.index == row)
					return true;
			return carried_tracked(row) || g_helperRows.count(row) != 0;
		}

		void forget_orphan(int row)
		{
			for (auto it = g_orphans.begin(); it != g_orphans.end();)
				it = it->row == row ? g_orphans.erase(it) : it + 1;
		}

		/// g_ignitionMutex HELD. Keep watching for a waiting cell's record after the cell stops waiting.
		void watch_late_locked(const ArmedCell &cell, ULONGLONG now, bool fromReset = false)
		{
			if (g_late.size() >= kMaxLate)
				g_late.pop_front();
			g_late.push_back({cell.x, cell.y, cell.z, cell.definition, g_preCreate, now + tnt_bridge_policy::kHelperLateMs,
				fromReset});
		}

		bool g_helperInFlight = false;     // one helper spawn at a time
		bool g_nativeOk = false, g_nativeChecked = false;
		uintptr_t g_base = 0;
		std::vector<void *> g_retiredCubes; // detached immediately, removed once physics TLS is available
		unsigned g_helpersFixed = 0, g_helperPhysicsFailed = 0;
		bool g_labelChecked = false, g_labelOk = false, g_labelBroken = false;
		using AliasKey = std::pair<uintptr_t, const block_cargo::Definition *>;
		std::map<AliasKey, uintptr_t> g_labelAlias; // (source, block definition) -> private alias
		std::set<AliasKey> g_labelSourceFailed; // failed builds are not replayed
		unsigned g_helpersLabeled = 0, g_helpersRelabeled = 0, g_helpersCarried = 0, g_tntRearmed = 0;
		void release_helper_physics(ArmedCell &cell, bool restoreMotion);
		void delete_tnt_record_locked(uintptr_t canonical_source, uint32_t actor, int row, const char *why,
			const block_cargo::Definition *definition);

		unsigned g_primed = 0, g_capped = 0, g_cooled = 0, g_voided = 0, g_self = 0, g_lit = 0, g_playerPlaced = 0,
			g_armedTripped = 0, g_helpersLinked = 0, g_helpersDeleted = 0, g_helpersLost = 0, g_blocksGone = 0;
		unsigned long long g_sweeps = 0;
		char g_status[256] = "Automatic: waits for the Minecraft link/world, then watches for TNT and cargo hits.";

		void status(const char *text)
		{
			std::snprintf(g_status, sizeof(g_status), "%s", text);
		}

		void reset_context(const char *why)
		{
			bool hadState = g_settle != 0 || !g_parcels.empty() || !g_deletes.empty() || g_helperInFlight
				|| !g_tntCarried.empty();
			std::deque<Ignition> unplace;
			{
				std::lock_guard<std::mutex> lock(g_ignitionMutex);
				hadState = hadState || !g_ignitions.empty() || !g_armed.empty();
				unplace.swap(g_ignitions);
				for (ArmedCell &cell : g_armed)
				{
					// Keep the body STATIC: restoring the vanilla dynamic motion here is what pushed the
					// parcel out of its block and onto its top. The record waits for its block to re-adopt it.
					release_helper_physics(cell, false);
					if (cell.phase == HelperPhase::waiting)
						watch_late_locked(cell, GetTickCount64(), true);
					if (cell.phase == HelperPhase::linked && cell.helper >= 0 && !cell.deleteAttempted)
					{
						if (g_orphans.size() >= kMaxOrphans)
							g_orphans.pop_front();
						g_orphans.push_back({cell.helper, cell.helperActor, cell.helperResource, cell.definition,
							cell.x, cell.y, cell.z});
					}
				}
				g_preCreate.clear();
				g_helperRows.clear();
				g_armedContents.clear();
				g_armed.clear(); // armed markers no longer correspond to blocks we can claim to control
				// loose TNT tracking ends here too: carried parcels become unmanaged ordinary cargo
				if (!g_tntCarried.empty())
				{
					hadState = true;
					logf("tnt bridge: %zu carried TNT parcel(s) left untracked by the context change",
						g_tntCarried.size());
					g_tntCarried.clear();
				}
			}
			g_deletes.clear();
			g_helperInFlight = false; // orphan helper cargo may remain; it is never deleted across a context boundary
			char cmd[160];
			for (const Ignition &ig : unplace)
			{
				// best effort: our own standing blocks must not survive a context change as clutter
				std::snprintf(cmd, sizeof(cmd), "{\"t\":\"cmd\",\"c\":\"setblock %d %d %d minecraft:air\"}", ig.x, ig.y, ig.z);
				host::send_raw(cmd);
			}
			if (hadState)
				logf("tnt bridge: baselines reset (%s)", why);
			g_parcels.clear();
			g_settle = 0;
			g_lastSweep = 0;
			g_frameDiv = 0;
		}

		// The engine calls the cargo stress test verified by fingerprint (cargo_test.cpp): creation and
		// removal of ordinary cargo. The bridge uses them ONLY for player-placed TNT blocks' helper cargo,
		// with the same no-retry deletion rules.
		uint64_t fnv(const uint8_t *p, size_t n)
		{
			uint64_t h = 0xcbf29ce484222325ull;
			for (size_t i = 0; i < n; ++i)
				h = (h ^ p[i]) * 0x100000001b3ull;
			return h;
		}

		bool native_ok()
		{
			if (g_nativeChecked)
				return g_nativeOk;
			g_nativeChecked = true;
			g_base = uintptr_t(GetModuleHandleW(nullptr));
			struct Region
			{
				uintptr_t rva;
				size_t size;
				uint64_t hash;
			};
			const Region regions[] = {
				{0x2cd6b20, 0xd8, 0x563a75d8d75b2c22ull}, // CreateBaggage body
				{0x2cd6d40, 0xb9, 0xd17a8c72a617a403ull}, // DeleteBaggage body
				{0x2cd1fe0, 0x38, 0xe892070daa6592f9ull}, // contents condition layout
				{0x2cd1f90, 0x38, 0xe4a393e129ccb8a9ull}, // coating condition layout
				{0x2c55090, 0x100, 0xc121900b8bc172b6ull}, // record +0xd8 -> manager live-entity table
				{0x2cb2e00, 0x1d0, 0x003e4c34387b2f9cull}, // cargo transform + live-entity notification
				{0x1be4fd0, 0x8, 0x0e418a6bb9705522ull}, // PCI motion setter
				{0x1be4db0, 0x60, 0xd651c97af838a07bull}, // PCI transform setter
				{0x1c3b590, 0x1b8, 0x5390529bc8bb7783ull}, // live Havok motion transition
			};
			for (const Region &r : regions)
				if (fnv(reinterpret_cast<const uint8_t *>(g_base + r.rva), r.size) != r.hash)
				{
					g_nativeOk = false;
					status("Unsupported or modified executable: no helper cargo (placed TNT blocks stay untripped by shots).");
					return false;
				}
			g_nativeOk = true;
			return true;
		}

		// --- Every hit on a cargo parcel, whatever the ammo -------------------------------------------------
		// Traced live (hardware watch + stack unwind, pistol vs Non-Lethal Assault Rifle): a shot does not damage
		// cargo directly. It queues a hit event (vtable rva 0x3d07e38, built by the copy ctor at 0x236d900) for the
		// entity it struck; a job worker delivers it through the listener loop at 0x237c5c0 to the cargo entity's
		// handler 0x2c6d8c0(entity, event), which alone calls the contents-damage routine 0x2c4d390. Non-lethal
		// rounds deliver the very same event (one per round) and only come out at zero damage inside 0x2c4d390,
		// so the handler is where a TNT helper can see those hits too. It has no direct callers (listener table
		// only) and fired for no reason other than hits on the parcel in the trace.
		constexpr uintptr_t kCargoHitHandlerRva = 0x2c6d8c0;
		constexpr uintptr_t kHitEventVtableRva = 0x3d07e38;
		constexpr size_t kCargoHitPrologue = 17; // mov [rsp+8],rbx; push rdi; sub rsp,20h; mov rax,[rcx+330h]
		constexpr uint8_t kCargoHitPrologueBytes[kCargoHitPrologue] = {
			0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x81, 0x30, 0x03, 0x00, 0x00};
		constexpr int kHitNotes = 32;
		struct HitNote
		{
			std::atomic<uintptr_t> entity{0};
			std::atomic<ULONGLONG> at{0};
			uintptr_t payload[8] = {}; // the event's first 0x40 bytes, for the decision log (written before entity)
		};
		struct HitSeen
		{
			uintptr_t entity;
			uintptr_t payload[8];
		};
		HitNote g_hitNotes[kHitNotes];
		std::atomic<unsigned> g_hitNext{0};
		std::atomic<unsigned> g_cargoHits{0};
		using CargoHitHandler = void (*)(void *, void *);
		CargoHitHandler g_cargoHitOriginal = nullptr; // trampoline: the original prologue, then a jump back
		bool g_hitHookTried = false, g_hitHookOk = false;

		// Runs on DS job threads for every hit event on any cargo: only note it (lock-free), then run the game's own
		// handler unchanged. The bridge's monitor decides what a note means for an armed TNT.
		void cargo_hit_detour(void *entity, void *event)
		{
			if (event != nullptr && *reinterpret_cast<const uintptr_t *>(event) == g_base + kHitEventVtableRva)
			{
				HitNote &n = g_hitNotes[g_hitNext.fetch_add(1) % kHitNotes];
				n.entity = 0;
				std::memcpy(n.payload, event, sizeof(n.payload));
				n.at = GetTickCount64();
				n.entity = reinterpret_cast<uintptr_t>(entity);
				g_cargoHits.fetch_add(1);
			}
			g_cargoHitOriginal(entity, event);
		}

		/// Once, on the game thread, after native_ok(): patch the handler's entry with a jump to the detour. The
		/// whole handler and the event constructor are fingerprinted first; any other build keeps the game's code.
		void install_cargo_hit_hook()
		{
			if (g_hitHookTried || !native_ok())
				return;
			g_hitHookTried = true;
			const auto *handler = reinterpret_cast<uint8_t *>(g_base + kCargoHitHandlerRva);
			if (fnv(handler, 0x6d) != 0x1dd6e6d00ffca2c2ull
				|| fnv(reinterpret_cast<const uint8_t *>(g_base + 0x236d900), 0x86) != 0x6b4d589dc84f1f5full
				|| std::memcmp(handler, kCargoHitPrologueBytes, kCargoHitPrologue) != 0)
			{
				logf("tnt bridge: cargo hit handler fingerprint mismatch; non-damaging hits will not light TNT");
				return;
			}
			// trampoline: the 17 original bytes (none RIP-relative) + jmp [rip+0] -> handler + 17
			auto *tramp = static_cast<uint8_t *>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
			if (tramp == nullptr)
			{
				logf("tnt bridge: cargo hit hook trampoline allocation failed");
				return;
			}
			std::memcpy(tramp, handler, kCargoHitPrologue);
			uint8_t *j = tramp + kCargoHitPrologue;
			j[0] = 0xff, j[1] = 0x25, j[2] = j[3] = j[4] = j[5] = 0;
			const uintptr_t back = g_base + kCargoHitHandlerRva + kCargoHitPrologue;
			std::memcpy(j + 6, &back, 8);
			g_cargoHitOriginal = reinterpret_cast<CargoHitHandler>(tramp);
			// entry patch: jmp [rip+0] -> detour, then nops over the rest of the copied prologue
			uint8_t patch[kCargoHitPrologue];
			patch[0] = 0xff, patch[1] = 0x25, patch[2] = patch[3] = patch[4] = patch[5] = 0;
			const uintptr_t detour = reinterpret_cast<uintptr_t>(&cargo_hit_detour);
			std::memcpy(patch + 6, &detour, 8);
			patch[14] = patch[15] = patch[16] = 0x90;
			DWORD old = 0;
			if (!VirtualProtect(const_cast<uint8_t *>(handler), kCargoHitPrologue, PAGE_EXECUTE_READWRITE, &old))
			{
				logf("tnt bridge: cargo hit hook could not unprotect the handler");
				return;
			}
			std::memcpy(const_cast<uint8_t *>(handler), patch, kCargoHitPrologue);
			VirtualProtect(const_cast<uint8_t *>(handler), kCargoHitPrologue, old, &old);
			FlushInstructionCache(GetCurrentProcess(), handler, kCargoHitPrologue);
			g_hitHookOk = true;
			logf("tnt bridge: cargo hit hook installed at rva %llx (every ammo type now reaches armed TNT)",
				(unsigned long long)kCargoHitHandlerRva);
		}

		/// Entities hit (any ammo) since the last call, at least `settleMs` old so the same event's contents damage,
		/// written right after the note, is already visible to the monitor. Consumes what it returns.
		std::vector<HitSeen> take_hit_entities(ULONGLONG now, ULONGLONG settleMs)
		{
			std::vector<HitSeen> out;
			for (HitNote &n : g_hitNotes)
			{
				const uintptr_t e = n.entity.load();
				if (e == 0 || now - n.at.load() < settleMs)
					continue;
				uintptr_t expected = e;
				if (n.entity.compare_exchange_strong(expected, 0) && now - n.at.load() <= 2000)
				{
					HitSeen h{e, {}};
					std::memcpy(h.payload, n.payload, sizeof(h.payload));
					out.push_back(h); // older notes are dropped: a stale hit never trips a newly armed block
				}
			}
			return out;
		}

		// Cargo-manager global (executable base + 0x7bf4968) and the record layout match cargo_test.cpp's verified
		// fingerprints and the external probe. Reads run under dsmc.cpp's guarded feature (a fault switches the
		// bridge off instead of crashing DS).
		uintptr_t manager()
		{
			const uintptr_t p = *reinterpret_cast<const uintptr_t *>(uintptr_t(GetModuleHandleW(nullptr)) + 0x7bf4968);
			return (p > 0x10000ULL && (p & 0xFULL) == 0) ? p : 0;
		}

		Sample sample(uintptr_t mgr, int index)
		{
			Sample s;
			const uint8_t *p = reinterpret_cast<const uint8_t *>(mgr + size_t(index) * kStride);
			s.present = p[0x41] != 0;
			s.index = index;
			if (!s.present)
				return s;
			s.resource = *reinterpret_cast<const uintptr_t *>(p + 0x48);
			s.name = *reinterpret_cast<const uint32_t *>(p + 0xe8);
			s.actor = (*reinterpret_cast<const uint32_t *>(p + 0xf4) & 0x1fff) | 0x6000;
			s.coating = *reinterpret_cast<const float *>(p + 0x50);
			s.contents = *reinterpret_cast<const float *>(p + 0x54);
			for (int i = 0; i < 3; ++i)
				s.pos[i] = reinterpret_cast<const double *>(p + 0x58)[i];
			return s;
		}

		bool pointer_ok(uintptr_t p)
		{
			return p >= 0x10000 && p < 0x00007fffffffffffULL && (p & 7) == 0;
		}

		bool label_code_ok()
		{
			// The fingerprints read ds.exe code at g_base + rva: never before native_ok() has set g_base
			// (an arm-phase re-adoption right after a save load labelled first and read address 0 + rva).
			if (!native_ok())
				return false;
			if (g_labelChecked)
				return g_labelOk;
			g_labelChecked = true;
			struct Region { uintptr_t rva; size_t size; uint64_t hash; };
			const Region regions[] = {
				{0x19f12f0, 0x79, 0xd89c1ae036eed574ull}, // typed allocation
				{0x19d5650, 0x30, 0xb08184b124feebcfull}, // raw text allocation
				{0x19f5e50, 0x57, 0x8f93d3eb8f41bf2eull}, // native reference release
				{0x3426a30, 0x5e, 0xbcbd74255324e969ull}, // DSGameBaggageListItem ctor (0x70)
				{0x1deb2a0, 0x38, 0x18209d1b0b3a6deeull}, // LocalizedTextResource ctor (0x38)
				{0x3434420, 0x70, 0x611d34318e7969ddull}, // item owns Contents at +0x40
				{0x3432640, 0x64, 0x6959af7860f25cc9ull}, // base owns localized name/description
				{0x1debd70, 0x65, 0x8acb863e08f35ab1ull}, // localized UTF-8 pointer +0x20 / length +0x28
				{0x2c25660, 0xea, 0xebc225d36eb87518ull}, // cargo record does NOT own/release its item pointer
				{0x2562f80, 0x5, 0x71c4201ff89adab2ull}, // DSBaggage2_GetListItem: raw [record +0x28]
				{0x2cd1fd0, 0x9, 0x412b96e32cd8c02dull}, // GetContentsDamageType: byte [item +0x3c]
			};
			for (const Region &r : regions)
				if (fnv(reinterpret_cast<const uint8_t *>(g_base + r.rva), r.size) != r.hash)
				{
					logf("tnt bridge: label code guard failed at RVA %llx; helper keeps original name", (unsigned long long)r.rva);
					return false;
				}
			// RTTI field metadata and enum values inspected in this DSDC executable.
			// Constructor fingerprints alone do not establish enum semantics.
			if (*reinterpret_cast<const uint32_t *>(g_base + 0x4dedf40) != 0x3c)
			{
				logf("cargo bridge: unsupported property field layout; private identity feature disabled");
				return false;
			}
			struct NativeProperty { uintptr_t entry; uint64_t value; const char *name; };
			const NativeProperty properties[] = {
				{0x3ed5ed8, 1, "Fragile"}, {0x3ed5f28, 3, "Danger"},
				{0x3ed5fa0, 6, "LivingThing"}, {0x3ed5fc8, 7, "MustKeepHorizontally"},
				{0x3ed5ff0, 8, "Cool"},
			};
			for (const auto &p : properties)
				if (*reinterpret_cast<const uint64_t *>(g_base + p.entry) != p.value
					|| std::strcmp(*reinterpret_cast<const char *const *>(g_base + p.entry + 8), p.name) != 0)
				{
					logf("cargo bridge: unsupported property enum %s; private identity feature disabled", p.name);
					return false;
				}
			g_labelOk = true;
			return true;
		}

		void label_add_ref(uintptr_t object)
		{
			if (object)
				_InterlockedIncrement(reinterpret_cast<volatile long *>(object + 0x18));
		}

		uintptr_t make_icon_contents(uintptr_t source, const char *icon)
		{
			// Typed Workshop export: DSGameRawMaterialtListItem.UiTextureBaseName is
			// a native String. Executable RTTI/constructors establish its live layout.
			struct Region { uintptr_t rva; size_t size; uint64_t hash; };
			const Region regions[] = {
				{0x3426840, 0x48, 0xb581b8e7929843a9ull}, // raw-material constructor, size 0x50
				{0x3425fd0, 0x29, 0x4b8ce9599d940c89ull}, // destroys String +0x38, then localized refs
				{0x190c410, 0x100, 0x67377c8fa1d9682aull}, // native String assign (bytes, length)
				{0x190d040, 0x74, 0xe79d558fff9b2c73ull}, // cached native String CRC
			};
			for (const auto &r : regions)
				if (fnv(reinterpret_cast<const uint8_t *>(g_base + r.rva), r.size) != r.hash)
					return 0;
			if (!pointer_ok(source) || *reinterpret_cast<const uintptr_t *>(source) != g_base + 0x3edb280
				|| *reinterpret_cast<const uint32_t *>(g_base + 0x4ded120) != 0x38
				|| *reinterpret_cast<const uint32_t *>(g_base + 0x4dedd90) != 0x48
				|| *reinterpret_cast<const uint32_t *>(g_base + 0x4df3054) != 0x50)
				return 0;
			const size_t length = std::strlen(icon);
			if (!length || length > 127) return 0;
			using Alloc = void *(*)(const void *);
			using Construct = void (*)(const void *, void *);
			const void *type = reinterpret_cast<const void *>(g_base + 0x4df3040);
			void *contents = reinterpret_cast<Alloc>(g_base + 0x19f12f0)(type);
			if (!contents) return 0;
			reinterpret_cast<Construct>(g_base + 0x3426840)(type, contents);
			block_cargo::copy_icon_contents_payload(contents, reinterpret_cast<const void *>(source));
			void *string = static_cast<char *>(contents) + 0x38;
			reinterpret_cast<void (*)(void *, const char *, int)>(g_base + 0x190c410)(string, icon, int(length));
			reinterpret_cast<void (*)(void *)>(g_base + 0x190d040)(string);
			if (std::strcmp(*reinterpret_cast<const char *const *>(string), icon) != 0) return 0;
			label_add_ref(*reinterpret_cast<const uintptr_t *>(static_cast<const char *>(contents) + 0x20));
			label_add_ref(*reinterpret_cast<const uintptr_t *>(static_cast<const char *>(contents) + 0x28));
			logf("cargo bridge: private icon contents %p -> %s (vanilla source %p unchanged)", contents, icon,
				reinterpret_cast<void *>(source));
			return uintptr_t(contents);
		}

		enum class LabelResult
		{
			ok,       // the record reads back our private TNT alias: nothing further to do
			transient, // identity not owned (yet) or a fleeting/unusable source state: retried until the helper's budget ends
			broken    // the label feature faulted and is disabled session-wide
		};

		uintptr_t label_alias(uintptr_t source, const block_cargo::Definition *definition)
		{
			const auto it = g_labelAlias.find({source, definition});
			return it != g_labelAlias.end() ? it->second : 0;
		}

		/// The canonical source item behind a record's current resource: an alias maps back to its
		/// source; anything else is its own source (e.g. a record the game rewrote off our alias).
		uintptr_t label_source_of(uintptr_t item)
		{
			for (const auto &pair : g_labelAlias)
				if (pair.second == item)
					return pair.first.first;
			return item;
		}

		// The native HUD formats item->LocalizedName, e.g. "Ceramics ({0})". Give helpers a private
		// item with the same type/name hash/contents/maxima and a separate literal "TNT" resource.
		// Ordinary Ceramics records and the global item/translation registries remain untouched.
		// A distinct Ceramics item instance gets its own alias; failed builds are never replayed, and
		// every pass with an unlabelled alias asserts again, which also repairs game-side item rewrites.
		LabelResult label_helper_raw(ArmedCell &cell, const Sample &cur)
		{
			if (g_labelBroken || !label_code_ok())
				return LabelResult::broken;
			const uintptr_t mgr = manager();
			if (mgr == 0)
				return LabelResult::transient;
			const auto &definition = *cell.definition;
			const AliasKey key{cell.helperResource, cell.definition};
			const uintptr_t alias = label_alias(cell.helperResource, cell.definition);
			// Owned identity first: the record is ours whether it reads the source item or our alias,
			// so a game-side rewrite never reads as identity loss (and the assert then repairs it).
			if (!block_cargo::same_helper_labelled(cur, cell.helper, cell.helperActor, cell.helperResource, alias))
				return LabelResult::transient;
			if (cur.resource == alias)
				return LabelResult::ok;
			// The record currently reads the source Ceramics item; validate it before anything else.
			if (*reinterpret_cast<const uintptr_t *>(cur.resource) != g_base + 0x3edb2f8
				|| *reinterpret_cast<const uint32_t *>(cur.resource + 0x34) != definition.helper)
				return LabelResult::transient; // placeholder states while the record realizes count as retryable
			uintptr_t ourAlias = alias;
			if (!ourAlias)
			{
				if (g_labelSourceFailed.count(key))
					return LabelResult::transient; // this source's build failed earlier; never replayed
				if (g_labelAlias.size() >= tnt_bridge_policy::kMaxLabelAliases)
					return LabelResult::transient; // capacity guard: further distinct item shapes stay unnamed
				const uintptr_t source = cell.helperResource;
				using Alloc = void *(*)(const void *);
				using RawAlloc = void *(*)(size_t);
				using Construct = void (*)(const void *, void *);
				const auto alloc = reinterpret_cast<Alloc>(g_base + 0x19f12f0);
				const void *nameType = reinterpret_cast<const void *>(g_base + 0x4a77f70);
				const void *itemType = reinterpret_cast<const void *>(g_base + 0x4df3100);
				auto makeText = [&](const char *value) -> void * {
					const size_t length = std::strlen(value);
					if (length > 65535) return nullptr;
					void *localized = alloc(nameType);
					char *text = static_cast<char *>(reinterpret_cast<RawAlloc>(g_base + 0x19d5650)(length + 1));
					if (!localized || !text) return nullptr;
					reinterpret_cast<Construct>(g_base + 0x1deb2a0)(nameType, localized);
					std::memcpy(text, value, length + 1);
					*reinterpret_cast<char **>(static_cast<char *>(localized) + 0x20) = text;
					*reinterpret_cast<uint16_t *>(static_cast<char *>(localized) + 0x28) = uint16_t(length);
					return localized;
				};
				void *name = makeText(definition.name);
				void *description = makeText(definition.description);
				void *item = alloc(itemType);
				if (!name || !description || !item)
				{
					g_labelSourceFailed.insert(key);
					return LabelResult::transient; // at most one abandoned initialization, reclaimed with the process
				}
				reinterpret_cast<Construct>(g_base + 0x3426a30)(itemType, item);
				block_cargo::copy_payload(item, reinterpret_cast<const void *>(source), uintptr_t(name), uintptr_t(description), definition);
				if (definition.icon)
				{
					const uintptr_t contents = make_icon_contents(
						*reinterpret_cast<const uintptr_t *>(static_cast<const char *>(item) + 0x40), definition.icon);
					if (!contents)
					{
						g_labelSourceFailed.insert(key);
						logf("cargo bridge: custom icon initialization failed for %s; alias not published", definition.block);
						return LabelResult::transient;
					}
					*reinterpret_cast<uintptr_t *>(static_cast<char *>(item) + 0x40) = contents;
				}
				// Match the three payload references released by the native item/base destructors.
				label_add_ref(uintptr_t(name));
				label_add_ref(*reinterpret_cast<const uintptr_t *>(static_cast<const char *>(item) + 0x28));
				label_add_ref(*reinterpret_cast<const uintptr_t *>(static_cast<const char *>(item) + 0x40));
				label_add_ref(uintptr_t(item)); // session root: helpers can come and go without invalidating the alias
				g_labelAlias.insert({key, uintptr_t(item)});
				ourAlias = uintptr_t(item);
			}
			const uintptr_t row = mgr + size_t(cell.helper) * kStride;
			const Sample before = sample(mgr, cell.helper);
			if (!block_cargo::same_helper(before, cell.helper, cell.helperActor, cur.resource))
				return LabelResult::transient;
			// This is a borrowed item pointer (the native cargo destructor never releases +0x48).
			// Our session root keeps the alias alive; do NOT release the shared original or add a
			// per-record alias reference that the game would never balance.
			*reinterpret_cast<volatile uintptr_t *>(row + 0x48) = ourAlias;
			const Sample after = sample(mgr, cell.helper);
			if (!block_cargo::same_helper(after, cell.helper, cell.helperActor, ourAlias))
				return LabelResult::transient;
			if (cell.labelLogged)
			{
				static ULONGLONG lastRelog = 0;
				const ULONGLONG now = GetTickCount64();
				++g_helpersRelabeled;
				if (now - lastRelog > 2000) // a persistent rewrite would spam; rate-gate the repair log
				{
					lastRelog = now;
					logf("tnt bridge: helper row %d display name re-asserted (the game rewrote the item; repaired)", cell.helper);
				}
			}
			else
			{
				cell.labelLogged = true;
				++g_helpersLabeled;
				logf("cargo bridge: helper row %d private identity %s, damage type %d; shared item untouched", cell.helper,
					definition.name, block_cargo::native_damage_type(definition.properties));
			}
			return LabelResult::ok;
		}

		void label_assert(ArmedCell &cell, const Sample &cur)
		{
			const ULONGLONG now = GetTickCount64();
			if (g_labelBroken || now < cell.labelRetryAt)
				return;
			LabelResult r = LabelResult::broken;
			// Optional cosmetics must not fault-disable the confirmed hitbox/detonation bridge.
			__try
			{
				r = label_helper_raw(cell, cur);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				g_labelBroken = true;
				logf("tnt bridge: private label setup faulted; label feature disabled, bridge retained");
			}
			if (r == LabelResult::ok)
			{
				cell.labelAttempt = 0;
				cell.labelRetryAt = 0;
				return;
			}
			if (cell.labelAttempt < tnt_bridge_policy::kLabelRetryPasses)
				++cell.labelAttempt;
			if (cell.labelAttempt >= tnt_bridge_policy::kLabelRetryPasses)
			{
				cell.labelRetryAt = now + 1000;
			}
		}

		// Resolve ONLY a still-owned helper, never a proximity-selected parcel. The native resolver's
		// array lookup is checked against both the entity's cargo-record backlink and PCI hit owner.
		bool helper_body(const ArmedCell &cell, uintptr_t &entity, uintptr_t &body)
		{
			const uintptr_t mgr = manager();
			if (!mgr || cell.helper < 0 || cell.helper >= kCount)
				return false;
			const Sample s = sample(mgr, cell.helper);
			if (!block_cargo::same_helper_labelled(s, cell.helper, cell.helperActor, cell.helperResource,
				label_alias(cell.helperResource, cell.definition)))
				return false;
			const uintptr_t record = mgr + size_t(cell.helper) * kStride + 0x20;
			const int index = *reinterpret_cast<const int *>(record + 0xd8);
			const int count = *reinterpret_cast<const int *>(mgr + 0x46d190);
			const uintptr_t table = *reinterpret_cast<const uintptr_t *>(mgr + 0x46d198);
			if (index < 0 || index >= count || count > kCount || !pointer_ok(table))
				return false;
			entity = reinterpret_cast<const uintptr_t *>(table)[index];
			if (!pointer_ok(entity) || *reinterpret_cast<const uintptr_t *>(entity) != g_base + 0x3dd8cc8
				|| *reinterpret_cast<const uintptr_t *>(entity + 0x330) != record)
				return false;
			body = *reinterpret_cast<const uintptr_t *>(entity + 0x3a8);
			return pointer_ok(body) && *reinterpret_cast<const uintptr_t *>(body) == g_base + 0x3bdde88
				&& *reinterpret_cast<const uintptr_t *>(body + 0x60) == entity + 0x38;
		}

		/// A linked helper must stay the STATIC body pinned at its block. Pointer identity alone is
		/// not enough: a hit/realization can hand the same record a dynamic body, which then settles
		/// on top of the TNT block and looks like a second helper parcel. Motion 3 = static.
		bool helper_pinned(uintptr_t body, const double centre[3])
		{
			if (!body)
				return false;
			const char *p = reinterpret_cast<const char *>(body);
			return *reinterpret_cast<const int *>(p + 0x5c) == 3
				&& tnt_bridge_policy::finite_pos(reinterpret_cast<const double *>(p + 0x98))
				&& tnt_bridge_policy::within(reinterpret_cast<const double *>(p + 0x98), centre, 0.05);
		}

		void release_helper_physics(ArmedCell &cell, bool restoreMotion)
		{
			if (cell.hitCube)
			{
				// The cube holds no entity reference. Clear its weak owner even across context changes,
				// before that entity can disappear; our cube reference keeps the PCI itself alive.
				if (!havokbox::detach_owner(cell.hitCube))
					logf("tnt bridge: helper cube owner detach failed; native cleanup requires restart");
				g_retiredCubes.push_back(cell.hitCube);
				cell.hitCube = nullptr;
			}
			uintptr_t entity = 0, body = 0;
			if (restoreMotion && cell.body && physics::thread_slot() != 0
				&& helper_body(cell, entity, body) && body == cell.body && entity == cell.entity
				&& *reinterpret_cast<const int *>(body + 0x5c) == 3)
			{
				using SetMotion = void (*)(void *, int);
				reinterpret_cast<SetMotion>(g_base + 0x1be4fd0)(reinterpret_cast<void *>(body), cell.originalMotion);
			}
		}

		/// Remove the Minecraft block we placed for this cell (put-down re-arm). Never called for a
		/// block the player placed: that one belongs to Minecraft and stays.
		void remove_bridge_block(const ArmedCell &cell)
		{
			note_own_removal(cell.x, cell.y, cell.z);
			char cmd[160];
			std::snprintf(cmd, sizeof(cmd), "{\"t\":\"cmd\",\"c\":\"setblock %d %d %d minecraft:air\"}",
				cell.x, cell.y, cell.z);
			host::send_raw(cmd);
		}

		/// The parcel is Sam's now: the block goes, the record joins the loose-TNT tracking (a put-down
		/// re-arms it elsewhere, an explosion removes it), and the cell ends. The block is only the
		/// parcel's anchor: without the parcel it can never be hit from DS, so it goes in both cases
		/// (player-placed or bridge-placed alike).
		void carry_off(ArmedCell &cell, const Sample &cur)
		{
			release_helper_physics(cell, false);
			g_helperRows.erase(cell.helper);
			g_armedContents.erase(cell.helper);
			remove_bridge_block(cell);
			if (!carried_tracked(cell.helper))
			{
				CarriedTnt tnt;
				tnt.definition = cell.definition;
				tnt.row = cell.helper;
				tnt.actor = cell.helperActor;
				tnt.resource = label_source_of(cur.resource); // canonical, whichever side of the pair it reads
				tnt.bx = cell.x;
				tnt.by = cell.y;
				tnt.bz = cell.z;
				if (tnt_bridge_policy::finite_pos(cur.pos))
					for (int i = 0; i < 3; ++i)
						tnt.pos[i] = cur.pos[i]; // the settle window starts from where he is holding it
				g_tntCarried.push_back(tnt);
			}
			++g_helpersCarried;
			cell.phase = HelperPhase::carried; // erased right after this loop
			std::snprintf(g_status, sizeof(g_status),
				"%s for MC(%d %d %d) was picked up: the block is gone; set it down to re-place it.",
				cell.definition->name, cell.x, cell.y, cell.z);
			logf("tnt bridge: helper row %d carried off by Sam; block MC(%d %d %d) removed, TNT parcel tracked for a re-put-down",
				cell.helper, cell.x, cell.y, cell.z);
		}

		/// The linked helper can no longer stand in for its block (body/identity gone). Give the block
		/// a fresh helper so it stays shootable, or remove it when the bridge placed it. Never leave a
		/// silent block behind: that is the un-detonatable state this repair exists for.
		void rearm_or_drop(ArmedCell &cell, const char *why)
		{
			if (cell.placedByBridge)
			{
				remove_bridge_block(cell);
				// The block is gone and its record is being deleted: the cell ends. Leaving it "unsure"
				// with the old row kept that row claimed forever, so the next record DS put in the
				// re-used row (a fresh helper for another block) could never be linked or named.
				cell.phase = HelperPhase::retired;
				cell.helper = -1;
				++g_helpersLost;
				logf("tnt bridge: block MC(%d %d %d) removed with its lost helper (%s)", cell.x, cell.y, cell.z, why);
				return;
			}
			if (cell.relinkCount >= tnt_bridge_policy::kMaxHelperRelinks)
			{
				cell.phase = HelperPhase::unsure;
				cell.helper = -1; // its record is being deleted; the row must not stay claimed by this cell
				++g_helpersLost;
				logf("tnt bridge: block MC(%d %d %d) keeps no helper after %u relinks (%s); shoot it in Minecraft",
					cell.x, cell.y, cell.z, cell.relinkCount, why);
				return;
			}
			++cell.relinkCount;
			cell.helper = -1;
			cell.helperActor = 0;
			cell.helperResource = 0;
			cell.entity = cell.body = 0;
			cell.originalMotion = 0;
			cell.physicsAttempted = false;
			cell.deleteAttempted = false;
			cell.labelLogged = false;
			cell.labelAttempt = 0;
			cell.labelRetryAt = 0;
			cell.awaySince = 0;
			cell.lostAt = 0;
			cell.phase = HelperPhase::arm;
			logf("tnt bridge: block MC(%d %d %d) re-arming with a fresh helper (%u/%u, %s)",
				cell.x, cell.y, cell.z, cell.relinkCount, tnt_bridge_policy::kMaxHelperRelinks, why);
		}

		void drain_retired_cubes()
		{
			if (physics::thread_slot() == 0)
				return;
			for (auto it = g_retiredCubes.begin(); it != g_retiredCubes.end();)
				if (havokbox::remove(*it))
					it = g_retiredCubes.erase(it);
				else
					++it; // removal refused before invocation (no TLS / broken Havok), not a replay
		}

		/// The three native pinning calls, fault-guarded: a native fault here disables only this cell's pin.
		bool pin_native(uintptr_t body, uintptr_t record, const game::WorldTransform *tf)
		{
			using SetMotion = void (*)(void *, int);
			using SetTransform = void (*)(void *, const game::WorldTransform *);
			using MoveCargo = void (*)(void *, const game::WorldTransform *, bool);
			__try
			{
				// Static (3), not disabled collision: bullets must still see this helper. Static/static
				// contacts cannot eject it from the Minecraft block's static collision box.
				reinterpret_cast<SetMotion>(g_base + 0x1be4fd0)(reinterpret_cast<void *>(body), 3);
				reinterpret_cast<MoveCargo>(g_base + 0x2cb2e00)(reinterpret_cast<void *>(record), tf, true);
				reinterpret_cast<SetTransform>(g_base + 0x1be4db0)(reinterpret_cast<void *>(body), tf);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		void fit_helper(ArmedCell &cell, const double centre[3])
		{
			if (cell.physicsAttempted)
				return;
			uintptr_t entity = 0, body = 0;
			if (!helper_body(cell, entity, body))
				return; // realization can lag the cargo-table insertion; no native mutation yet
			{
				// Only a body the game has finished realizing: the same body for kBodySettleMs. A garage vehicle
				// withdrawal re-creates every nearby cargo body; re-pinning them on the very next frame crashed DS
				// mid-rebuild (3 of 12 helpers pinned, then gone, no fault the guard could catch).
				const ULONGLONG now = GetTickCount64();
				if (body != cell.bodySeen)
				{
					cell.bodySeen = body;
					cell.bodySince = now;
					return;
				}
				if (now - cell.bodySince < tnt_bridge_policy::kBodySettleMs)
					return;
			}
			if (cell.placedByBridge)
			{
				// A parcel Sam just set down or threw: pin it only once its own physics body is a plain
				// dynamic body that has stopped moving. Pinning one the game was still handling (both
				// crashes followed a thrown/put-down Dirt Block, before its STATIC line) took DS down.
				const ULONGLONG now = GetTickCount64();
				const int motion = *reinterpret_cast<const int *>(body + 0x5c);
				const double *bp = reinterpret_cast<const double *>(body + 0x98);
				if (motion != 1 || !tnt_bridge_policy::finite_pos(bp)
					|| (cell.restSince != 0 && !tnt_bridge_policy::within(bp, cell.restPos, 0.02)))
					cell.restSince = 0;
				if (cell.restSince == 0)
				{
					if (motion == 1 && tnt_bridge_policy::finite_pos(bp))
					{
						cell.restSince = now;
						std::memcpy(cell.restPos, bp, sizeof(cell.restPos));
					}
					return;
				}
				if (now - cell.restSince < tnt_bridge_policy::kPutDownRestMs)
					return;
			}
			cell.physicsAttempted = true; // native calls below are never replayed after partial failure
			cell.entity = entity;
			cell.body = body;
			cell.originalMotion = *reinterpret_cast<const int *>(body + 0x5c);
			// An adopted helper (kept static across a context reset) is already pinned on this centre by
			// an earlier pass; its vanilla motion was the dynamic 1 every fresh helper is required to have.
			if (cell.originalMotion == 3 && helper_pinned(body, centre))
				cell.originalMotion = 1;
			if (cell.originalMotion != 1 || !havokbox::init(nullptr))
			{
				++g_helperPhysicsFailed;
				logf("tnt bridge: helper row %d static cube unavailable (motion %d); no mutation", cell.helper, cell.originalMotion);
				return;
			}
			game::WorldTransform tf{};
			for (int i = 0; i < 3; ++i)
			{
				tf.pos[i] = centre[i];
				tf.col[i][i] = 1.0f;
			}
			const uintptr_t record = manager() + size_t(cell.helper) * kStride + 0x20;
			if (cell.placedByBridge) // breadcrumb: a native crash during the pin now names its record
				logf("tnt bridge: pinning put-down row %d (body at rest %llu ms)", cell.helper,
					(unsigned long long)(GetTickCount64() - cell.restSince));
			if (!pin_native(body, record, &tf))
			{
				++g_helperPhysicsFailed;
				logf("tnt bridge: helper row %d pin faulted natively; left unpinned, no retry", cell.helper);
				return;
			}
			const uint32_t filter = *reinterpret_cast<const uint32_t *>(body + 0x58);
			cell.hitCube = havokbox::spawn_owned(centre, reinterpret_cast<void *>(entity + 0x38), filter);
			if (!cell.hitCube)
			{
				++g_helperPhysicsFailed;
				logf("tnt bridge: helper row %d frozen but cube creation failed; no retry", cell.helper);
				return;
			}
			const bool fixed = *reinterpret_cast<const int *>(body + 0x5c) == 3
				&& tnt_bridge_policy::within(reinterpret_cast<const double *>(body + 0x98), centre, 0.01)
				&& *reinterpret_cast<void **>(static_cast<char *>(cell.hitCube) + 0x60)
					== reinterpret_cast<void *>(entity + 0x38);
			if (!fixed)
			{
				++g_helperPhysicsFailed;
				release_helper_physics(cell, false);
				logf("tnt bridge: helper row %d static/centre/owner readback failed; cube retired, no retry", cell.helper);
				return;
			}
			++g_helpersFixed;
			logf("tnt bridge: helper row %d STATIC at DS(%.3f %.3f %.3f), 1m owned hit cube %p, entity %p filter %x",
				cell.helper, centre[0], centre[1], centre[2], cell.hitCube, reinterpret_cast<void *>(entity), filter);
		}

		/// Locked schedule/dedupe/accelerate: a pending block for the same cell lights at the earliest
		/// of the two deadlines, so a shot into a standing block detonates it now. When any of the
		/// contributing events is instant, the merged one stays instant.
		void schedule_ignition_locked(int x, int y, int z, ULONGLONG due, int parcelIndex, bool staged)
		{
			for (Ignition &ig : g_ignitions)
			{
				if (ig.x == x && ig.y == y && ig.z == z)
				{
					ig.due = ig.due < due ? ig.due : due;
					ig.staged = ig.staged && staged;
					return;
				}
			}
			g_ignitions.push_back({x, y, z, due, parcelIndex, staged});
		}

		void schedule_ignition(int x, int y, int z, ULONGLONG due, int parcelIndex)
		{
			std::lock_guard<std::mutex> lock(g_ignitionMutex);
			schedule_ignition_locked(x, y, z, due, parcelIndex, false);
		}

		void prime(int index, const Sample &prev, const Sample &now, bool immediate)
		{
			double mc[3];
			tnt_bridge_policy::to_minecraft(now.pos, host::y_offset(), mc);
			char cmd[176];
			// One step, no standing block: the lit TNT manages the cargo hit itself. NoGravity keeps it in
			// position (pile terrain has no MC ground under it); Minecraft owns the fuse and everything after.
			// A very nearby blast lights it instantly (fuse:1); otherwise Minecraft's standard fuse applies.
			if (immediate)
				std::snprintf(cmd, sizeof(cmd), "{\"t\":\"cmd\",\"c\":\"summon minecraft:tnt %.2f %.2f %.2f {NoGravity:1b,fuse:1}\"}",
					mc[0], mc[1], mc[2]);
			else
				std::snprintf(cmd, sizeof(cmd), "{\"t\":\"cmd\",\"c\":\"summon minecraft:tnt %.2f %.2f %.2f {NoGravity:1b}\"}",
					mc[0], mc[1], mc[2]);
			host::send_raw(cmd);
			++g_primed;
			logf("tnt bridge: lit TNT at MC(%.2f %.2f %.2f) row %d actor %x contents %.1f -> %.1f (%s)", mc[0], mc[1],
				mc[2], index, now.actor, prev.contents, now.contents, immediate ? "instant" : "standard fuse");
			std::snprintf(g_status, sizeof(g_status), "Lit TNT at MC(%.1f %.1f %.1f) from row %d (contents %.0f -> %.0f), %s.",
				mc[0], mc[1], mc[2], index, prev.contents, now.contents,
				immediate ? "detonating at once (heavy damage or very near blast)" : "Minecraft's own fuse");
			// A TNT parcel loose with Sam that explodes in his hands: the record leaves with the blast,
			// exactly like an armed block's helper does (same one watched deletion, never retried).
			if (const CarriedTnt *tnt = carried_tnt(index))
			{
				std::lock_guard<std::mutex> lock(g_ignitionMutex);
				delete_tnt_record_locked(tnt->resource, now.actor, index, "exploded while carried", tnt->definition);
			}
		}

		/// g_ignitionMutex HELD. Issues the ONE watched deletion for a TNT record: identity (either side
		/// of the source/alias pair) is checked immediately before the single DeleteBaggage call, never
		/// retried, and a re-detected detonation cannot double-issue while the watch lingers.
		void delete_tnt_record_locked(uintptr_t canonical_source, uint32_t actor, int row, const char *why,
			const block_cargo::Definition *definition)
		{
			for (const DeleteWatch &w : g_deletes)
				if (w.index == row)
					return; // this record already has its one deletion in flight
			const uintptr_t mgr = manager();
			if (mgr == 0)
			{
				++g_helpersLost;
				return;
			}
			const Sample s = sample(mgr, row);
			const uintptr_t alias = label_alias(canonical_source, definition);
			if (!s.present || s.actor != actor
				|| (s.resource != canonical_source && (alias == 0 || s.resource != alias)))
			{
				++g_helpersLost;
				logf("tnt bridge: TNT record row %d changed identity before its deletion; left in place untracked", row);
				return;
			}
			// The watch accepts either side of our alias pair afterwards: the label assert stops running
			// for this row now, so a late game-side item rewrite would otherwise read as identity loss
			// and void the only verification attempt.
			g_deletes.push_back({row, actor, s.resource, s.resource == canonical_source ? alias : canonical_source,
				GetTickCount64() + 10000}); // watched in helper_pass
			using Delete = void (*)(uint32_t);
			reinterpret_cast<Delete>(g_base + 0x2cd6d40)(actor);
			logf("tnt bridge: TNT record row %d actor %x delete issued once (no retries) (%s)", row, actor, why);
		}

		void erase_carried(int row)
		{
			for (auto it = g_tntCarried.begin(); it != g_tntCarried.end(); ++it)
				if (it->row == row)
				{
					g_tntCarried.erase(it);
					return;
				}
		}

		/// Detonates an armed block now and converts its linked helper into a watched single-attempt
		/// deletion (the helper is expressed once; a timeout or identity change ends the watch). Call with
		/// g_ignitionMutex HELD. `staged` lights Minecraft's own fuse instead of firing at once.
		void trip_armed_locked(std::deque<ArmedCell>::iterator it, ULONGLONG tripTime, const char *why, bool staged)
		{
			if (!it->definition->minecraftTnt)
			{
				// Ordinary blocks do not acquire TNT behavior just by sharing the lifecycle.
				remove_bridge_block(*it);
				const auto cell = *it;
				release_helper_physics(*it, false);
				g_armed.erase(it);
				g_helperRows.erase(cell.helper);
				g_armedContents.erase(cell.helper);
				if (cell.helper >= 0 && !cell.deleteAttempted)
					delete_tnt_record_locked(cell.helperResource, cell.helperActor, cell.helper, why, cell.definition);
				return;
			}
			bool found = false;
			for (Ignition &ig : g_ignitions)
			{
				if (ig.x == it->x && ig.y == it->y && ig.z == it->z)
				{
					ig.due = ig.due < tripTime ? ig.due : tripTime;
					ig.staged = ig.staged && staged;
					found = true;
				}
			}
			if (!found)
				g_ignitions.push_back({it->x, it->y, it->z, tripTime, -1, staged});
			logf("tnt bridge: armed block at MC(%d %d %d) tripped (%s)", it->x, it->y, it->z, why);
			const int row = it->helper;
			const uint32_t actor = it->helperActor;
			const uintptr_t resource = it->helperResource;
			const auto *definition = it->definition;
			const bool linked = it->phase == HelperPhase::linked && row >= 0 && !it->deleteAttempted;
			release_helper_physics(*it, false); // detach the cube BEFORE deleting its native damage owner
			g_armed.erase(it);
			++g_armedTripped;
			if (!linked)
				return;
			g_helperRows.erase(row);
			erase_carried(row); // defensive: a tripped helper must never also sit in the loose tracking
			delete_tnt_record_locked(resource, actor, row, why, definition);
		}

		// A TNT block the player placed through the build passthrough: armed, standing until tripped. The
		// master-server announced it via {"t":"tntplaced"}. No proximity link: the helper pass spawns a
		// helper cargo at the block's own coordinates (guarded passes below) and that cargo IS the shot
		// detector: a real hit drop on it detonates the block, then the helper leaves via DeleteBaggage.
		void on_player_block_impl(int x, int y, int z, const block_cargo::Definition *definition)
		{
			bool redundant = false;
			{
				std::lock_guard<std::mutex> lock(g_ignitionMutex);
				for (const Ignition &ig : g_ignitions)
					if (ig.x == x && ig.y == y && ig.z == z)
						redundant = true;
				for (ArmedCell &arm : g_armed)
					if (arm.x == x && arm.y == y && arm.z == z && arm.phase != HelperPhase::retired)
					{
						redundant = true;
						if (arm.gone && arm.definition == definition)
							arm.gone = false; // the same block came back while its helper was still being created
					}
				if (!redundant)
					g_armed.push_back({x, y, z, definition});
			}
			++g_playerPlaced;
			std::snprintf(g_status, sizeof(g_status),
				"%s at MC(%d %d %d) registered: helper cargo is created at the block position.", definition->name, x, y, z);
		}

		// The player shot a TNT block (attack while the crosshair is on it): light it now. Consumes a matching
		// armed block (and its helper) if one exists; the schedule dedupe keeps other blocks intact.
		void on_player_shot_impl(int x, int y, int z)
		{
			std::lock_guard<std::mutex> lock(g_ignitionMutex);
			bool consumed = false;
			for (auto it = g_armed.begin(); it != g_armed.end();)
			{
				if (it->x == x && it->y == y && it->z == z)
				{
					trip_armed_locked(it, GetTickCount64() + tnt_bridge_policy::kTripFuseMs, "player attack", false); // erases
					consumed = true;
					it = g_armed.begin();
				}
				else
					++it;
			}
			(void)consumed;
			schedule_ignition_locked(x, y, z, GetTickCount64() + tnt_bridge_policy::kTripFuseMs, -1, false);
			++g_playerPlaced;
		}

		/// The block left without this bridge: primed with flint and steel, broken, or blown up. Whatever lit
		/// it owns the blast, so its pending ignition is cancelled and the helper cargo (that same TNT) is
		/// retired instead of surviving as a second parcel that dealt its damage again.
		void on_block_removed_impl(int x, int y, int z)
		{
			if (consume_own_removal(x, y, z))
				return; // the bridge itself put this block out (strip on ignition, pickup): keep the parcel
			std::lock_guard<std::mutex> lock(g_ignitionMutex);
			bool cancelled = false;
			for (auto it = g_ignitions.begin(); it != g_ignitions.end();)
			{
				if (it->x == x && it->y == y && it->z == z)
				{
					it = g_ignitions.erase(it);
					cancelled = true;
				}
				else
					++it;
			}
			bool retired = false;
			for (auto it = g_armed.begin(); it != g_armed.end(); ++it)
			{
				if (it->x != x || it->y != y || it->z != z || it->phase == HelperPhase::retired)
					continue;
				if (it->phase == HelperPhase::waiting)
				{
					// Its CreateBaggage call is already queued: erasing the cell here stranded the new
					// parcel loose at the old spot and kept g_helperInFlight set forever. Let the waiting
					// pass finish identification, then retire that record with the block.
					it->gone = true;
					break;
				}
				const int row = it->helper;
				const uint32_t actor = it->helperActor;
				const uintptr_t resource = it->helperResource;
				const auto *definition = it->definition;
				const bool linked = it->phase == HelperPhase::linked && row >= 0 && !it->deleteAttempted;
				release_helper_physics(*it, false); // detach the cube before deleting its native damage owner
				g_armed.erase(it);
				if (linked)
				{
					g_helperRows.erase(row);
					g_armedContents.erase(row);
					erase_carried(row);
					delete_tnt_record_locked(resource, actor, row, "its block was destroyed", definition);
					retired = true;
				}
				break;
			}
			// A helper left pinned by a context reset goes with its block, exactly like a linked one.
			for (auto it = g_orphans.begin(); it != g_orphans.end();)
			{
				if (it->x != x || it->y != y || it->z != z)
				{
					++it;
					continue;
				}
				const Orphan o = *it;
				it = g_orphans.erase(it);
				if (row_claimed_locked(o.row))
					continue; // re-adopted or otherwise owned since: never delete a live cell's record
				delete_tnt_record_locked(o.resource, o.actor, o.row, "its untracked block was destroyed", o.definition);
				retired = true;
			}
			// Once carried, the parcel no longer belongs to its former coordinate.
			// A later replacement/removal at that coordinate must not delete transported cargo.
			// Carried TNT's own detonation retires its record directly in prime().
			if (cancelled || retired)
			{
				++g_blocksGone;
				logf("tnt bridge: block MC(%d %d %d) left without the bridge (ignition cancelled %d, helper retired %d)",
					x, y, z, cancelled ? 1 : 0, retired ? 1 : 0);
				std::snprintf(g_status, sizeof(g_status),
					"TNT block MC(%d %d %d) was primed or broken outside the bridge: no second blast, parcel retired.", x, y, z);
			}
		}

		/// A Minecraft attack (a melee swing or a traced ranged hit) made contact with an armed TNT's
		/// parcel/hitbox: ranged weapons fire the block at once, melee lights the burn. Call with
		/// g_ignitionMutex HELD. Returns false when the entity is no armed helper (nothing consumed).
		bool on_tnt_attack_hit_locked(void *entity, bool ranged)
		{
			if (entity == nullptr)
				return false;
			for (auto it = g_armed.begin(); it != g_armed.end(); ++it)
			{
				const ArmedCell &cell = *it;
				if (!cell.definition->minecraftTnt || cell.phase != HelperPhase::linked || cell.helper < 0 || cell.entity != reinterpret_cast<uintptr_t>(entity))
					continue;
				trip_armed_locked(it, GetTickCount64() + tnt_bridge_policy::kTripFuseMs,
					ranged ? "Minecraft ranged weapon" : "Minecraft melee", !ranged); // erases
				return true;
			}
			return false;
		}

		/// Armed-link shot detection: any real contents drop on a linked helper row trips its armed block.
		/// Threshold sits above observed gradual wear (-12..-24 per observed step).
		void monitor_armed_links(const game::Snapshot &snap)
		{
			std::lock_guard<std::mutex> lock(g_ignitionMutex);
			if (g_armed.empty())
			{
				g_armedContents.clear();
				return;
			}
			std::unordered_set<int> want;
			for (const ArmedCell &arm : g_armed)
				if (arm.definition->minecraftTnt && arm.phase == HelperPhase::linked && arm.helper >= 0)
					want.insert(arm.helper);
			const uintptr_t mgr = manager();
			if (mgr == 0)
				return;
			std::unordered_map<int, bool> trippedRows; // row -> true = light the burn (melee-sized chunk), false = instant
			for (const int row : want)
			{
				const Sample s = sample(mgr, row);
				bool owned = false;
				for (const ArmedCell &arm : g_armed)
					if (arm.phase == HelperPhase::linked && arm.helper == row
						&& block_cargo::same_helper_labelled(s, row, arm.helperActor, arm.helperResource,
							label_alias(arm.helperResource, arm.definition)))
						owned = true;
				if (!owned || !std::isfinite(s.contents))
				{
					g_armedContents.erase(row);
					continue;
				}
				const auto last = g_armedContents.find(row);
				const double drop = last != g_armedContents.end() ? last->second - s.contents : 0.0;
				if (drop >= double(tnt_bridge_policy::kArmedTripDrop))
					trippedRows.insert({row, !tnt_bridge_policy::instant_hit_drop(drop)});
				else if (drop > 0.5)
				{
					// A real but sub-threshold drop: the shot reached the helper. Rate-gated so a
					// wear tick cannot spam the log, but a weapon hit is always identifiable.
					static ULONGLONG lastSmallLog = 0;
					const ULONGLONG now = GetTickCount64();
					if (now - lastSmallLog >= 1000)
					{
						lastSmallLog = now;
						logf("tnt bridge: helper row %d contents %.3f -> %.3f (drop %.3f below trip %.1f)", row,
							last->second, s.contents, drop, double(tnt_bridge_policy::kArmedTripDrop));
					}
				}
				g_armedContents[row] = s.contents;
			}
			// Hits that did no contents damage (Non-Lethal Assault Rifle rounds) still reach the parcel's hit
			// handler: they light the fuse. A hit that also dropped contents keeps the verdict above.
			// The same event also arrives when Sam grabs or bumps the parcel (no damage either): a damage-free hit
			// counts only while Sam is out of touching distance of the block.
			std::unordered_set<int> hitOnly;
			const float yOff = host::y_offset();
			for (const HitSeen &hit : take_hit_entities(GetTickCount64(), 120))
				for (const ArmedCell &arm : g_armed)
				{
					if (arm.phase != HelperPhase::linked || arm.helper < 0 || arm.entity != hit.entity
						|| !want.count(arm.helper) || trippedRows.count(arm.helper))
						continue;
					double centre[3];
					tnt_bridge_policy::ds_from_minecraft(arm.x, arm.y, arm.z, yOff, centre);
					const bool touching = snap.ok && tnt_bridge_policy::within(snap.sam.pos, centre,
						tnt_bridge_policy::kHitTouchM);
					const uintptr_t *q = hit.payload;
					logf("tnt bridge: damage-free hit on MC(%d %d %d) helper row %d, Sam %.2f m away: %s "
						"(event %llx %llx %llx %llx %llx %llx %llx %llx)", arm.x, arm.y, arm.z, arm.helper,
						snap.ok ? std::sqrt(tnt_bridge_policy::dist2(snap.sam.pos, centre)) : -1.0,
						touching ? "ignored, Sam is touching it" : "lights the fuse",
						(unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
						(unsigned long long)q[3], (unsigned long long)q[4], (unsigned long long)q[5],
						(unsigned long long)q[6], (unsigned long long)q[7]);
					if (!touching && trippedRows.insert({arm.helper, true}).second)
						hitOnly.insert(arm.helper);
				}
			if (trippedRows.empty())
				return;
			const ULONGLONG when = GetTickCount64() + tnt_bridge_policy::kTripFuseMs;
			for (auto it = g_armed.begin(); it != g_armed.end();)
			{
				const auto trip = it->phase == HelperPhase::linked && it->helper >= 0 ? trippedRows.find(it->helper) : trippedRows.end();
				if (trip == trippedRows.end())
				{
					++it;
					continue;
				}
				// a weapon/explosive-sized drop fires at once; a melee-sized one lights the burn
				trip_armed_locked(it, when,
					hitOnly.count(it->helper) ? "hit without cargo damage lit the fuse"
						: trip->second ? "melee-sized hit lit the fuse" : "helper cargo was shot",
					trip->second);
				it = g_armed.begin();
			}
		}

		/// g_ignitionMutex HELD (only called from helper_pass). Loose TNT parcels: while still on Sam
		/// they just follow him; when one comes to rest away from his body, he has put it down — adopt
		/// the very same record as the new block's own helper and place the Minecraft block there (no
		/// second spawn). Identity/world loss ends the tracking instead.
		void carried_pass(const game::Snapshot &snap, ULONGLONG now, uintptr_t mgr)
		{
			if (g_tntCarried.empty() || mgr == 0)
				return;
			for (auto it = g_tntCarried.begin(); it != g_tntCarried.end();)
			{
				const Sample s = sample(mgr, it->row);
				const bool owned = block_cargo::same_helper_labelled(s, it->row, it->actor, it->resource,
					label_alias(it->resource, it->definition));
				if (!owned || !tnt_bridge_policy::finite_pos(s.pos))
				{
					logf("tnt bridge: carried TNT row %d left the world (donated/vanished/save load); tracking ends", it->row);
					it = g_tntCarried.erase(it);
					continue;
				}
				// Keep all identity fields asserted while carried, too (the game can rewrite items).
				ArmedCell carriedLabel{};
				carriedLabel.definition = it->definition;
				carriedLabel.helper = it->row;
				carriedLabel.helperActor = it->actor;
				carriedLabel.helperResource = it->resource;
				carriedLabel.labelLogged = true;
				label_assert(carriedLabel, s);
				const bool stable = tnt_bridge_policy::within(s.pos, it->pos, tnt_bridge_policy::kCarriedTntSettleM);
				if (!stable)
				{
					std::memcpy(it->pos, s.pos, sizeof(it->pos));
					it->settledAt = 0;
					++it;
					continue;
				}
				if (it->settledAt == 0)
					it->settledAt = now;
				const bool apart = !tnt_bridge_policy::within(s.pos, snap.sam.pos, tnt_bridge_policy::kCarriedTntSamGapM);
				if (!apart || now - it->settledAt < tnt_bridge_policy::kCarriedTntSettleMs)
				{
					++it;
					continue;
				}
				// Support under the parcel — this measurement is also the drop gate: cargo still in
				// Sam's hands rides about a metre above whatever is beneath it (and a melee swing can
				// throw it far from his centre), while a put-down bag rests on that support. Anchors,
				// most visual first: the depth scan's cached walkable top, else the support rays
				// straight under the parcel. A whole MC cell is placed at the free cell above the
				// support plane, the same convention user-placed blocks and the terrain fill use.
				double mc[3];
				tnt_bridge_policy::to_minecraft(s.pos, host::y_offset(), mc);
				int cellPos[3];
				tnt_bridge_policy::block_cell(mc, cellPos);
				bool haveSupport = false;
				double planeMc = 0.0;
				const char *source = "resting origin";
				float scannedFrom = 0.0f;
				int scannedTop = 0;
				if (ground::lookup(cellPos[0], cellPos[2], scannedTop, scannedFrom))
				{
					haveSupport = true;
					source = "scanned column top";
					planeMc = double(scannedTop + 1); // the terrain fill's top face
				}
				else if (physics::thread_slot() != 0)
				{
					// the parcel's own live entity, to exclude it (and everything carried by it) from the ray
					const uintptr_t record = mgr + size_t(it->row) * kStride + 0x20;
					const uintptr_t table = *reinterpret_cast<const uintptr_t *>(mgr + 0x46d198);
					if (pointer_ok(table)
						&& *reinterpret_cast<const int *>(record + 0xd8) >= 0
						&& *reinterpret_cast<const int *>(record + 0xd8) < *reinterpret_cast<const int *>(mgr + 0x46d190))
					{
						void *parcel = reinterpret_cast<void *>(
							reinterpret_cast<const uintptr_t *>(table)[*reinterpret_cast<const int *>(record + 0xd8)]);
						const double from[3] = {s.pos[0], s.pos[1], s.pos[2] + 1.2};
						const double to[3] = {s.pos[0], s.pos[1], s.pos[2] - 2.5};
						// Two ray lanes: the game's walkable layer also sees the collision copy of the
						// rendered terrain, which can stand up to half a block above the real sand;
						// "Ray vs Static" sees the real terrain itself. Of the readings that hit, take
						// the one nearest the bag (its own contact is the real surface).
						physics::Hit leg{}, stat{};
						const bool legHit = physics::intersect_line(from, to, physics::kLayerPlayerLegIK, parcel, leg) && leg.hit;
						const bool statHit = physics::intersect_line(from, to, physics::kLayerRayVsStatic, parcel, stat) && stat.hit;
						const double planeZ = legHit && statHit
							? (std::fabs(leg.pos[2] - s.pos[2]) <= std::fabs(stat.pos[2] - s.pos[2]) ? leg.pos[2] : stat.pos[2])
							: (legHit ? leg.pos[2] : (statHit ? stat.pos[2] : 0.0));
						const char *lane = legHit && statHit
							? (std::fabs(leg.pos[2] - s.pos[2]) <= std::fabs(stat.pos[2] - s.pos[2]) ? "walkable" : "static")
							: (legHit ? "walkable" : (statHit ? "static" : ""));
						if (lane[0] != '\0')
						{
							haveSupport = true;
							source = "support ray";
							planeMc = planeZ + double(host::y_offset());
							logf("tnt bridge: support ray readings for row %d: walkable %.3f, static %.3f, resting %.3f -> using %s plane %.3f",
								it->row, legHit ? leg.pos[2] : -1.0, statHit ? stat.pos[2] : -1.0, s.pos[2], lane, planeZ);
						}
					}
				}
				if (!haveSupport)
				{
					++it; // no support reading: cannot tell a put-down from a held bag, so keep tracking
					continue;
				}
				const bool resting = mc[1] < planeMc + tnt_bridge_policy::kCarriedTntRestM;
				if (!tnt_bridge_policy::carried_dropped(true, it->settledAt, now, apart, resting))
				{
					static ULONGLONG lastHeldNote = 0;
					if (now - lastHeldNote > 2000)
					{
						lastHeldNote = now;
						logf("tnt bridge: carried TNT row %d is %.2f m above its support (%s); still in hand",
							it->row, mc[1] - planeMc, source);
					}
					++it;
					continue;
				}
				cellPos[1] = int(std::floor(planeMc + 0.5)); // the free cell above the support plane
				logf("tnt bridge: put-down anchor for row %d: %s puts the block bottom at MC y %d (parcel %.3f, plane %.3f)",
					it->row, source, cellPos[1], mc[1], planeMc);
				bool alreadyArmed = false;
				for (const ArmedCell &arm : g_armed)
					if (arm.x == cellPos[0] && arm.y == cellPos[1] && arm.z == cellPos[2])
						alreadyArmed = true;
				for (const Ignition &ig : g_ignitions)
					if (ig.x == cellPos[0] && ig.y == cellPos[1] && ig.z == cellPos[2])
						alreadyArmed = true;
				if (alreadyArmed)
				{
					it->settledAt = now; // hold the re-arm for another settle window instead of spamming the cell
					++it;
					continue;
				}
				ArmedCell &cell = g_armed.emplace_back();
				cell.definition = it->definition;
				cell.x = cellPos[0];
				cell.y = cellPos[1];
				cell.z = cellPos[2];
				cell.phase = HelperPhase::linked;
				cell.helper = it->row;
				cell.helperActor = s.actor;
				cell.helperResource = it->resource;
				cell.queued = now;
				cell.deleteAttempted = false;
				cell.placedByBridge = true; // this block exists only for the re-arm: remove it with the cell
				g_helperRows.insert(it->row);
				g_armedContents[it->row] = s.contents;
				char cmd[160];
				std::snprintf(cmd, sizeof(cmd), "{\"t\":\"cmd\",\"c\":\"setblock %d %d %d %s\"}",
					cellPos[0], cellPos[1], cellPos[2], cell.definition->block);
				host::send_raw(cmd);
				++g_tntRearmed;
				std::snprintf(g_status, sizeof(g_status),
					"TNT set down at MC(%d %d %d): the block is armed there again; a hit detonates it and the parcel goes.",
					cellPos[0], cellPos[1], cellPos[2]);
				logf("tnt bridge: carried TNT row %d put down (actor %x, contents %.0f); block MC(%d %d %d) armed with the same record",
					it->row, s.actor, s.contents, cellPos[0], cellPos[1], cellPos[2]);
				it = g_tntCarried.erase(it);
			}
		}

		/// The armed state machine, on guarded passes only: baseline exclusions, spawn the helper with the
		/// verified CreateBaggage, identify it, and watch the single-attempt deletions to their outcome.
		/// g_ignitionMutex HELD. Make `c` the cell's helper and give it its block name in the same pass.
		void link_helper_locked(ArmedCell &cell, const Sample &c, const char *what)
		{
			cell.helper = c.index;
			cell.helperActor = c.actor;
			cell.helperResource = label_source_of(c.resource);
			cell.phase = HelperPhase::linked;
			cell.gone = false;
			cell.deleteAttempted = false;
			cell.labelLogged = false;
			cell.labelAttempt = 0;
			cell.labelRetryAt = 0;
			label_assert(cell, c); // rename on discovery, before the first linked/physics pass
			g_helperRows.insert(c.index);
			g_armedContents[c.index] = c.contents;
			forget_orphan(c.index);
			++g_helpersLinked;
			logf("tnt bridge: %s (row %d actor %x) for block MC(%d %d %d)", what, c.index, c.actor, cell.x, cell.y, cell.z);
		}

		double dist2(const double a[3], const double b[3])
		{
			const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
			return dx * dx + dy * dy + dz * dz;
		}

		/// True when `pos` lies strictly nearer some late watch's block than `centre` (that record is the
		/// late one, not the in-flight call's).
		bool nearer_late_watch(const double pos[3], const double centre[3], const block_cargo::Definition *definition,
			float yOff)
		{
			for (const LateWatch &w : g_late)
			{
				if (w.definition->helper != definition->helper)
					continue;
				double c[3];
				tnt_bridge_policy::ds_from_minecraft(w.x, w.y, w.z, yOff, c);
				if (dist2(pos, c) < dist2(pos, centre))
					return true;
			}
			return false;
		}

		/// A fresh, unowned record of `definition`'s helper type near `centre`, absent from `pre`.
		bool fresh_helper(const Sample &s, const block_cargo::Definition *definition, const double centre[3],
			const std::unordered_set<unsigned long long> &pre, double radius = tnt_bridge_policy::kHelperFindM)
		{
			return s.present && s.name == definition->helper && s.resource > 0x10000ULL && tnt_bridge_policy::finite_pos(s.pos)
				&& block_cargo::full_contents(s.contents, *reinterpret_cast<const uint32_t *>(s.resource + 0x54))
				&& tnt_bridge_policy::within(s.pos, centre, radius)
				&& pre.count((unsigned long long)(unsigned)s.index << 32 | s.actor) == 0 && !row_claimed_locked(s.index);
		}

		/// Late records: link to their block if it still has no helper, else delete them as our surplus.
		void late_pass(ULONGLONG now, uintptr_t mgr, float yOff)
		{
			if (g_late.empty() || mgr == 0)
				return;
			std::deque<LateWatch> current;
			current.swap(g_late); // watches added below (a displaced in-flight call) land in g_late
			for (auto wit = current.begin(); wit != current.end();)
			{
				double centre[3];
				tnt_bridge_policy::ds_from_minecraft(wit->x, wit->y, wit->z, yOff, centre);
				// A row that left the table after the snapshot can be re-used by the late record.
				for (auto pit = wit->pre.begin(); pit != wit->pre.end();)
				{
					const Sample s = sample(mgr, int(*pit >> 32));
					pit = (!s.present || s.actor != uint32_t(*pit) || s.name != wit->definition->helper)
						? wit->pre.erase(pit) : std::next(pit);
				}
				// The block whose create call is in flight right now owns whatever lands nearer to it:
				// taking that record handed every new block's helper to the previous block.
				bool haveWaiting = false;
				double waitingCentre[3] = {};
				for (const ArmedCell &cell : g_armed)
					if (cell.phase == HelperPhase::waiting)
					{
						tnt_bridge_policy::ds_from_minecraft(cell.x, cell.y, cell.z, yOff, waitingCentre);
						haveWaiting = true;
					}
				std::vector<Sample> found;
				for (int i = 0; i < kCount && found.size() < 2; ++i)
				{
					const Sample s = sample(mgr, i);
					if (fresh_helper(s, wit->definition, centre, wit->pre, wit->fromReset ? 1.5 : tnt_bridge_policy::kHelperFindM)
						&& !(haveWaiting && dist2(s.pos, waitingCentre) <= dist2(s.pos, centre)))
						found.push_back(s);
				}
				if (found.size() != 1)
				{
					if (found.size() > 1 || now >= wit->until)
					{
						logf("tnt bridge: late helper watch for MC(%d %d %d) ended (%zu candidates)", wit->x, wit->y, wit->z,
							found.size());
						wit = current.erase(wit);
					}
					else
						++wit;
					continue;
				}
				const Sample c = found[0];
				ArmedCell *owner = nullptr;
				for (ArmedCell &cell : g_armed)
					if (cell.x == wit->x && cell.y == wit->y && cell.z == wit->z && cell.definition == wit->definition
						&& !cell.gone
						&& (cell.phase == HelperPhase::arm || cell.phase == HelperPhase::pending
							|| cell.phase == HelperPhase::waiting
							|| (cell.phase == HelperPhase::unsure && cell.helper < 0)))
						owner = &cell;
				if (owner)
				{
					if (owner->phase == HelperPhase::waiting)
					{
						// Its own newer create call is still in flight: that record becomes the surplus.
						watch_late_locked(*owner, now);
						g_helperInFlight = false;
						g_preCreate.clear();
					}
					link_helper_locked(*owner, c, "late helper linked");
				}
				else if (!wit->fromReset)
					delete_tnt_record_locked(c.resource, c.actor, c.index, "late helper with no block needing it",
						wit->definition);
				else
					logf("tnt bridge: late record row %d near MC(%d %d %d) left alone (no block needs it, after a reset)",
						c.index, wit->x, wit->y, wit->z);
				wit = current.erase(wit);
			}
			for (LateWatch &w : current)
				g_late.push_back(std::move(w));
			while (g_late.size() > kMaxLate)
				g_late.pop_front();
		}

		void helper_pass(const game::Snapshot &snap)
		{
			std::lock_guard<std::mutex> lock(g_ignitionMutex);
			const ULONGLONG now = GetTickCount64();
			const uintptr_t mgr = manager();

			// deletion outcomes first (never retried, 10 s then unknown)
			for (auto dit = g_deletes.begin(); dit != g_deletes.end();)
			{
				const Sample s = mgr != 0 ? sample(mgr, dit->index) : Sample{};
				if (!mgr || !s.present)
				{
					++g_helpersDeleted;
					// The retired row is gone: stop guarding it against sweep priming.
					g_helperRows.erase(dit->index);
					g_armedContents.erase(dit->index);
					logf("tnt bridge: helper row %d actor %x verified deleted", dit->index, dit->actor);
					dit = g_deletes.erase(dit);
					continue;
				}
				if (s.actor != dit->actor || (s.resource != dit->resource && s.resource != dit->sibling))
				{
					++g_helpersLost;
					logf("tnt bridge: helper row %d identity changed while waiting for deletion", dit->index);
					dit = g_deletes.erase(dit);
					continue;
				}
				if (now >= dit->deadline)
				{
					++g_helpersLost;
					logf("tnt bridge: helper row %d deletion never verified within 10 s; no retry", dit->index);
					dit = g_deletes.erase(dit);
					continue;
				}
				++dit;
			}

			const float yOff = host::y_offset();
			late_pass(now, mgr, yOff);
			std::vector<int> destroyedHelpers; // linked records that left the table while their block was armed
			for (auto it = g_armed.begin(); it != g_armed.end(); ++it)
			{
				ArmedCell &cell = *it;
				double centre[3];
				tnt_bridge_policy::ds_from_minecraft(cell.x, cell.y, cell.z, yOff, centre);
				if (cell.phase == HelperPhase::linked)
				{
					const Sample cur = mgr != 0 ? sample(mgr, cell.helper) : Sample{};
					const bool owned = mgr != 0
						&& block_cargo::same_helper_labelled(cur, cell.helper, cell.helperActor,
							cell.helperResource, label_alias(cell.helperResource, cell.definition));
					// Sam picking the pinned parcel up is the only way its position can leave its block.
					// The verdict is debounced and only needs the record to still ride with Sam: no upper
					// distance bound, because a sprint/vehicle/hitch can carry it past any band in one
					// pass, and deciding "no verdict" there is what stranded the block under a parcel
					// Sam was already holding.
					const bool away = owned && tnt_bridge_policy::carried_with_sam(cur.pos, snap.sam.pos)
						&& tnt_bridge_policy::carried_pickup(cur.pos, centre);
					if (!away)
						cell.awaySince = 0;
					else if (cell.awaySince == 0)
						cell.awaySince = now;
					// Support it: the block goes away and the parcel becomes his ordinary (TNT-named)
					// cargo, never deleted or chased by this bridge afterwards.
					if (away && (cell.hitCube || cell.physicsAttempted)
						&& now - cell.awaySince >= tnt_bridge_policy::kHelperAwayMs)
					{
						carry_off(cell, cur);
						continue;
					}
					uintptr_t entity = 0, body = 0;
					const bool bodyOk = cell.hitCube && helper_body(cell, entity, body)
						&& entity == cell.entity && body == cell.body;
					if (cell.hitCube && !bodyOk)
					{
						// Debounced: a transient miss while cargo is realized is not a lost helper.
						// While the Minecraft inventory is over DS, DS realizes no cargo bodies at all
						// (every helper "lost" its body at once, 25 ms after it opened): no verdicts then.
						if (cell.lostAt == 0 || host::inventory_open())
							cell.lostAt = now;
						if (now - cell.lostAt >= tnt_bridge_policy::kHelperLostMs)
						{
							// A body change is how the game hands our pinned parcel to Sam (it
							// re-realizes the record in his hands while our static body keeps its
							// old position until then). Judging only on position missed that, left
							// the block standing with its hit cube detached, and a later shot primed
							// a second TNT at the parcel. Re-read the record: away from its block and
							// still with Sam means he has it.
							const Sample again = sample(mgr, cell.helper);
							const bool stillOurs = again.present
								&& block_cargo::same_helper_labelled(again, cell.helper, cell.helperActor,
									cell.helperResource, label_alias(cell.helperResource, cell.definition));
							if (stillOurs && tnt_bridge_policy::carried_with_sam(again.pos, snap.sam.pos)
								&& tnt_bridge_policy::carried_pickup(again.pos, centre))
							{
								carry_off(cell, again);
							}
							else if (stillOurs)
							{
								// The record is still ours: only its body moved (a hit re-realizes the
								// parcel). Rebuild the shot detector on that same record. Spawning a
								// fresh helper here duplicated the parcel and left the block with a
								// detector that never realized a hit cube - it could not be shot again.
								uintptr_t entity = 0, body = 0;
								if (helper_body(cell, entity, body))
								{
									release_helper_physics(cell, false);
									cell.entity = cell.body = 0;
									cell.originalMotion = 0;
									cell.physicsAttempted = false;
									cell.lostAt = 0;
									logf("tnt bridge: helper row %d body changed; rebuilding its hit cube on the same record",
										cell.helper);
								}
								else if (now - cell.lostAt >= tnt_bridge_policy::kHelperRebindMs)
								{
									// The record exists but never got a usable body. Retire THAT record
									// before spawning a replacement: leaving it in the world produced a
									// second TNT parcel that became physical and settled on the block.
									release_helper_physics(cell, false);
									delete_tnt_record_locked(cell.helperResource, cell.helperActor, cell.helper,
										"helper body never returned", cell.definition);
									bool retiring = false;
									for (const DeleteWatch &w : g_deletes)
										if (w.index == cell.helper)
										{
											retiring = true;
											break;
										}
									g_armedContents.erase(cell.helper);
									// g_helperRows keeps guarding the old row until its deletion is
									// verified, so the sweep can never prime that orphan.
									if (retiring)
										rearm_or_drop(cell, "helper body never returned");
									else
									{
										// The record could not be retired (identity race): never create
										// a second helper beside a parcel we could not delete.
										cell.phase = HelperPhase::unsure;
										++g_helpersLost;
										logf("tnt bridge: helper row %d could not be retired; block left for clicks/near blasts",
											cell.helper);
									}
								}
								// else: wait for the cargo to realize; never create a second helper meanwhile
							}
							else
							{
								// The helper record left the table (or its slot was reused): the block's
								// only shot detector was destroyed. A weapon/explosion hit is what
								// removes it here, so detonate rather than silently re-arming a block
								// nobody can shoot any more.
								release_helper_physics(cell, false);
								g_helperRows.erase(cell.helper);
								g_armedContents.erase(cell.helper);
								destroyedHelpers.push_back(cell.helper);
							}
						}
						continue;
					}
					cell.lostAt = 0;
					// A hit can hand the record a fresh DYNAMIC body that then slides onto the block.
					// Re-freeze and re-pin the same record; never leave a second, physical TNT parcel.
					if (bodyOk && !helper_pinned(cell.body, centre))
					{
						release_helper_physics(cell, false);
						cell.entity = cell.body = 0;
						cell.originalMotion = 0;
						cell.physicsAttempted = false;
						logf("tnt bridge: helper row %d drifted off its block; re-pinning the same record", cell.helper);
					}
					label_assert(cell, cur); // asserts the display name on every ready pass and repairs game rewrites
					fit_helper(cell, centre);
					continue;
				}
				if (cell.phase == HelperPhase::arm)
				{
					if (mgr == 0 || !native_ok())
						continue; // adoption labels and pins: the native layer must be verified first
					// Re-adopt this block's own helper when one is still pinned on its centre (a context
					// reset keeps it static there). Spawning beside it left a second parcel per block.
					// A helper the game kept across a restart reloads as plain "Ceramics" and settles
					// inside the block, not on its centre (0.88 m low was observed): it is still this
					// block's parcel and it takes the shots, so adopt anything of the helper type inside
					// the block's own cell - the nearest one - and retire the rest.
					std::vector<Sample> inside;
					for (int i = 0; i < kCount; ++i)
					{
						const Sample s = sample(mgr, i);
						if (!s.present || s.name != cell.definition->helper || s.resource <= 0x10000ULL
							|| !tnt_bridge_policy::finite_pos(s.pos) || !std::isfinite(s.contents)
							|| !tnt_bridge_policy::in_block_cell(s.pos, centre) || row_claimed_locked(i))
							continue;
						inside.push_back(s);
					}
					std::sort(inside.begin(), inside.end(), [&](const Sample &a, const Sample &b) {
						return dist2(a.pos, centre) < dist2(b.pos, centre);
					});
					int adopted = -1;
					for (const Sample &s : inside)
					{
						const int i = s.index;
						const uintptr_t source = label_source_of(s.resource);
						if (adopted < 0)
						{
							adopted = i;
							cell.helper = i;
							cell.helperActor = s.actor;
							cell.helperResource = source;
							cell.phase = HelperPhase::linked;
							cell.deleteAttempted = false;
							g_helperRows.insert(i);
							g_armedContents[i] = s.contents;
							forget_orphan(i);
							label_assert(cell, s);
							++g_helpersLinked;
							logf("tnt bridge: helper re-adopted (row %d actor %x) for block MC(%d %d %d)", i, s.actor,
								cell.x, cell.y, cell.z);
						}
						else
						{
							// Another helper-type parcel in the same cell is an earlier session's duplicate.
							forget_orphan(i);
							delete_tnt_record_locked(source, s.actor, i, "duplicate helper on its block", cell.definition);
						}
					}
					if (adopted < 0)
						cell.phase = HelperPhase::pending; // the create call happens on a later guarded pass
					continue;
				}
				if (cell.phase == HelperPhase::pending)
				{
					if (g_helperInFlight || mgr == 0 || !native_ok() || g_labelBroken || !label_code_ok())
						continue;
					if (!snap.ok || !tnt_bridge_policy::within(centre, snap.sam.pos, tnt_bridge_policy::kMaxDistanceM))
						continue; // re-check when the player is near enough to see the block
					// Everything of this helper type that exists right before our create call is not ours.
					g_preCreate.clear();
					for (int i = 0; i < kCount; ++i)
					{
						const Sample s = sample(mgr, i);
						if (s.present && s.name == cell.definition->helper)
							g_preCreate.insert((unsigned long long)(unsigned)i << 32 | s.actor);
					}
					g_helperInFlight = true;
					cell.queued = now;
					cell.phase = HelperPhase::waiting;
					game::WorldTransform tf{};
					tf.pos[0] = centre[0], tf.pos[1] = centre[1], tf.pos[2] = centre[2];
					tf.col[0][0] = 1.0f, tf.col[1][1] = 1.0f, tf.col[2][2] = 1.0f; // identity basis; the game settles upright cargo
					using Create = void (*)(uint32_t, const game::WorldTransform *);
					reinterpret_cast<Create>(g_base + 0x2cd6b20)(cell.definition->helper, &tf);
					logf("tnt bridge: helper creation queued at DS(%.2f %.2f %.2f) for block MC(%d %d %d)", centre[0],
						centre[1], centre[2], cell.x, cell.y, cell.z);
					continue;
				}
				if (cell.phase == HelperPhase::waiting)
				{
					std::vector<Sample> candidates;
					if (mgr != 0)
					{
						// A snapshot row that left the table since can be re-used by our new record
						// (actor ids follow the row): it no longer marks that row as pre-existing.
						for (auto pit = g_preCreate.begin(); pit != g_preCreate.end();)
						{
							const Sample s = sample(mgr, int(*pit >> 32));
							pit = (!s.present || s.actor != uint32_t(*pit) || s.name != cell.definition->helper)
								? g_preCreate.erase(pit) : std::next(pit);
						}
						// only a record that appeared after our create call, and that no block owns
						for (int i = 0; i < kCount && int(candidates.size()) < 2; ++i)
						{
							const Sample s = sample(mgr, i);
							if (fresh_helper(s, cell.definition, centre, g_preCreate)
								&& !nearer_late_watch(s.pos, centre, cell.definition, yOff))
								candidates.push_back(s);
						}
						if (candidates.empty() && !cell.diagLogged && now - cell.queued > 1500)
						{
							// Once per cell: why nothing qualified (a record left as plain cargo otherwise has no trace).
							cell.diagLogged = true;
							logf("tnt bridge: no helper yet for MC(%d %d %d) after %llu ms; helper-type rows within 30 m:",
								cell.x, cell.y, cell.z, (unsigned long long)(now - cell.queued));
							unsigned listed = 0;
							for (int i = 0; i < kCount && listed < 16; ++i)
							{
								const Sample s = sample(mgr, i);
								if (!s.present || s.name != cell.definition->helper || !tnt_bridge_policy::finite_pos(s.pos)
									|| !tnt_bridge_policy::within(s.pos, centre, 30.0))
									continue;
								++listed;
								const double dx = s.pos[0] - centre[0], dy = s.pos[1] - centre[1], dz = s.pos[2] - centre[2];
								const uint32_t max = s.resource > 0x10000ULL
									? *reinterpret_cast<const uint32_t *>(s.resource + 0x54) : 0;
								logf("tnt bridge:   row %d actor %x d %.2f (dz %+.2f) contents %.0f/%u pre %d claimed %d", i,
									s.actor, std::sqrt(dx * dx + dy * dy + dz * dz), dz, s.contents, max,
									int(g_preCreate.count((unsigned long long)(unsigned)i << 32 | s.actor)),
									int(row_claimed_locked(i)));
							}
							if (listed == 0)
								logf("tnt bridge:   (none)");
						}
					}
					if (candidates.size() == 1 && cell.gone)
					{
						// The block left while this helper was being created: it goes with the block.
						const Sample &c = candidates[0];
						g_helperInFlight = false;
						g_preCreate.clear();
						cell.phase = HelperPhase::retired;
						delete_tnt_record_locked(c.resource, c.actor, c.index, "its block was removed during creation",
							cell.definition);
					}
					else if (candidates.size() == 1)
					{
						g_helperInFlight = false;
						g_preCreate.clear();
						link_helper_locked(cell, candidates[0], "helper linked");
					}
					else if (candidates.size() > 1)
					{
						cell.phase = cell.gone ? HelperPhase::retired : HelperPhase::unsure;
						g_helperInFlight = false;
						g_preCreate.clear();
						++g_helpersLost;
						logf("tnt bridge: ambiguous helpers (%zu) for block MC(%d %d %d): it stays armed for attack/near-blast only",
							candidates.size(), cell.x, cell.y, cell.z);
					}
					else if (now - cell.queued > tnt_bridge_policy::kArmedHelperSpawnMs)
					{
						watch_late_locked(cell, now); // the record may still arrive: it must not stay plain cargo
						g_preCreate.clear();
						cell.phase = cell.gone ? HelperPhase::retired : HelperPhase::unsure;
						g_helperInFlight = false;
						++g_helpersLost;
						logf("tnt bridge: no helper appeared for block MC(%d %d %d) within %u ms", cell.x, cell.y, cell.z,
							tnt_bridge_policy::kArmedHelperSpawnMs);
					}
					continue;
				}
			}
			// A helper record that vanished while its block was armed was destroyed by a hit: fire
			// that block now instead of leaving it standing with no shot detector.
			if (!destroyedHelpers.empty())
			{
				const ULONGLONG tripAt = now + tnt_bridge_policy::kTripFuseMs;
				for (const int row : destroyedHelpers)
				{
					for (auto it = g_armed.begin(); it != g_armed.end();)
					{
						if (it->phase != HelperPhase::linked || it->helper != row)
						{
							++it;
							continue;
						}
						it->deleteAttempted = true; // the record already left: there is nothing to delete
						trip_armed_locked(it, tripAt, "helper cargo destroyed", false); // erases
						break;
					}
				}
			}
			// carry-off cells finished their one capture: remove them so no later pass chases their parcel
			for (auto it = g_armed.begin(); it != g_armed.end();)
			{
				if (it->phase == HelperPhase::carried || it->phase == HelperPhase::retired)
					it = g_armed.erase(it);
				else
					++it;
			}
			// loose TNT parcels: Sam's put-down re-arms the same record as a new block elsewhere
			carried_pass(snap, now, mgr);
		}

		/// Due armed detonations: strip the block (so even a tripped block never leaves clutter) and light a
		/// primed TNT in the same cell; Minecraft owns the fuse and blast from that moment.
		void pump_ignitions()
		{
			std::lock_guard<std::mutex> lock(g_ignitionMutex);
			const ULONGLONG now = GetTickCount64();
			std::deque<Ignition> due;
			for (const Ignition &ig : g_ignitions)
				if (now >= ig.due)
					due.push_back(ig);
			if (due.empty())
				return;
			for (const Ignition &ig : due)
			{
				note_own_removal(ig.x, ig.y, ig.z);
				char cmd[176];
				std::snprintf(cmd, sizeof(cmd), "{\"t\":\"cmd\",\"c\":\"setblock %d %d %d minecraft:air\"}", ig.x, ig.y, ig.z);
				host::send_raw(cmd);
				// staged: melee-class hits light the burn and Minecraft's own fuse carries it (visible stage);
				// everything else fires the moment it stands lit (fuse:1).
				// The cell's centre is b + 0.5 numerically. Appending ".5" to the integer text printed -2011.5 for block
				// -2011 (the centre of block -2012), so on negative coordinates the lit TNT appeared one block over.
				std::snprintf(cmd, sizeof(cmd), "{\"t\":\"cmd\",\"c\":\"summon minecraft:tnt %.1f %d %.1f {NoGravity:1b%s}\"}",
					double(ig.x) + 0.5, ig.y, double(ig.z) + 0.5, ig.staged ? "" : ",fuse:1");
				host::send_raw(cmd);
				++g_lit;
			}
			std::deque<Ignition> remaining;
			for (const Ignition &ig : g_ignitions)
				if (now < ig.due)
					remaining.push_back(ig);
			g_ignitions.swap(remaining);
		}

		void sweep(const game::Snapshot &snap)
		{
			const uintptr_t mgr = g_manager;
			const ULONGLONG now = GetTickCount64();
			unsigned primedThisSweep = 0;
			for (int i = 0; i < kCount; ++i)
			{
				const Sample s = sample(mgr, i);
				if (s.present && g_helperRows.count(i) != 0)
				{
					g_parcels.erase(i); // helpers are the armed path's data and must never chain-prime
					continue;
				}
				auto it = g_parcels.find(i);
				Parcel parcel = (it != g_parcels.end()) ? it->second : Parcel{};
				const auto *carried = carried_tnt(i);
				if (!carried || !block_cargo::may_prime(s, carried->definition, i, carried->actor, carried->resource,
						label_alias(carried->resource, carried->definition))
					|| !tnt_bridge_policy::finite_pos(s.pos))
				{
					if (it != g_parcels.end() && (it->second.sampled.present))
						++g_voided; // a tracked parcel left the table: its condition state is gone, no event can be attributed
					g_parcels.erase(i);
					continue;
				}
				if (g_settle < tnt_bridge_policy::kBaseSweeps)
				{
					parcel.sampled = s; // settle sweeps only learn, never prime
					g_parcels[i] = parcel;
					continue;
				}
				if (!parcel.sampled.present || !tnt_bridge_policy::within(s.pos, snap.sam.pos, tnt_bridge_policy::kMaxDistanceM))
				{
					parcel.sampled = s;
					g_parcels[i] = parcel;
					continue;
				}
				if (tnt_bridge_policy::damage_event(parcel.sampled, s, carried->definition->helper))
				{
					if (tnt_bridge_policy::within_self_blast(parcel.primed, now))
					{
						// Its own primed TNT detonated on this parcel: absorb the drop, never re-prime it.
						++g_self;
						parcel.sampled = s;
						g_parcels[i] = parcel;
						continue;
					}
					if (primedThisSweep < tnt_bridge_policy::kMaxPrimedPerSweep
						&& parcel.primed + tnt_bridge_policy::kParcelCooldownMs <= now && g_throttle.allow(now))
					{
						// A weapon/explosive-sized drop (thrown, used as a club, shot) detonates the carried TNT at
						// once, like an armed block's helper; only a smaller hit lights Minecraft's fuse.
						prime(i, parcel.sampled, s, parcel.immediate
							|| tnt_bridge_policy::instant_hit_drop(parcel.sampled.contents - s.contents));
						parcel.immediate = false;
						parcel.primed = now;
						parcel.sampled = s;
						g_parcels[i] = parcel;
						++primedThisSweep;
						continue;
					}
					// Refused (cooldown/window/sweep cap): keep parcel.sampled so this very drop stays eligible next sweep.
					if (parcel.primed + tnt_bridge_policy::kParcelCooldownMs > now)
						++g_cooled;
					else
						++g_capped;
					g_parcels[i] = parcel;
					continue;
				}
				parcel.sampled = s;
				g_parcels[i] = parcel;
			}
			// settle counting per sweep, not per row
			if (g_settle < tnt_bridge_policy::kBaseSweeps)
				++g_settle;
			++g_sweeps;
			g_lastSweep = now;
		}

		unsigned g_blastDamaged = 0, g_blastDestroyed = 0;

		// The reverse route: a Minecraft explosion (summoned TNT, creeper, whatever Minecraft decides) also
		// damages DS cargo contents. Same verified table layout as the primer; the written values are the
		// values the game itself would produce. Identity/presence is checked immediately before each write.
		void on_blast_impl(const double ds[3], float radius)
		{
			if (ds == nullptr || !tnt_bridge_policy::finite_pos(ds))
				return;
			const uintptr_t mgr = g_manager ? g_manager : manager();
			if (mgr == 0)
				return;
			int touched = 0;
			for (int i = 0; i < kCount; ++i)
			{
				if (g_helperRows.count(i) != 0)
					continue; // helpers do not chain-prime; their block is the armed path's reaction
				const Sample s = sample(mgr, i);
				if (!s.present || s.resource <= 0x10000ULL || !tnt_bridge_policy::finite_pos(s.pos))
					continue;
				if (!std::isfinite(s.contents) || s.contents <= 0.0)
					continue;
				const double d = std::sqrt((s.pos[0] - ds[0]) * (s.pos[0] - ds[0]) + (s.pos[1] - ds[1]) * (s.pos[1] - ds[1])
					+ (s.pos[2] - ds[2]) * (s.pos[2] - ds[2]));
				const uint32_t contentsMax = *reinterpret_cast<const uint32_t *>(s.resource + 0x54);
				const double drop = tnt_bridge_policy::blast_drop(contentsMax, d, double(radius));
				if (drop < 1.0)
					continue;
				if (drop >= tnt_bridge_policy::kMinDropUnits && tnt_bridge_policy::detonate_immediately(d))
				{
					auto it = g_parcels.find(i);
					Parcel &p = it != g_parcels.end() ? it->second : g_parcels[i];
					p.immediate = true; // this blast will prime it: light straight away, no standing phase
				}
				double after = s.contents - drop;
				if (after < 0.0)
					after = 0.0;
				if (after >= s.contents)
					continue;
				uint8_t *row = reinterpret_cast<uint8_t *>(mgr + size_t(i) * kStride);
				if (!row[0x41]) // recheck presence immediately before the write: the row may have recycled meanwhile
					continue;
				if (!g_helperRows.count(i))
					*reinterpret_cast<volatile float *>(row + 0x54) = float(after); // helpers keep their contents state
				++touched;
				++g_blastDamaged;
				if (after == 0.0)
				{
					++g_blastDestroyed;
					logf("tnt bridge: BLAST destroyed row %d actor %x r %.1f at %.1f %.1f %.1f (contents %.1f)",
						i, s.actor, radius, ds[0], ds[1], ds[2], s.contents);
				}
				else
					logf("tnt bridge: blast row %d actor %x r %.1f contents %.1f -> %.1f", i, s.actor, radius, s.contents, after);
			}
			if (touched)
			{
				std::snprintf(g_status, sizeof(g_status),
					"Minecraft blast hit %d cargo row(s) in radius %.1f; future drops light follow-up TNT (throttled).",
					touched, radius);
			}
			// armed player blocks the blast can trip: a very close blast detonates them as the user expects
			const float yOff = host::y_offset();
			const ULONGLONG tripTime = GetTickCount64() + tnt_bridge_policy::kTripFuseMs;
			std::lock_guard<std::mutex> lock(g_ignitionMutex);
			for (auto it = g_armed.begin(); it != g_armed.end();)
			{
				double centre[3];
				tnt_bridge_policy::ds_from_minecraft(it->x, it->y, it->z, yOff, centre);
				const double dx = centre[0] - ds[0], dy = centre[1] - ds[1], dz = centre[2] - ds[2];
				if (std::sqrt(dx * dx + dy * dy + dz * dz) <= tnt_bridge_policy::kImmediateM)
				{
					trip_armed_locked(it, tripTime, "very near blast", false); // erases
					it = g_armed.begin();
				}
				else
					++it;
			}
		}
	}

	// Public entry point for damage.cpp's TNT block, under f_damage's fault guard.
	void on_minecraft_blast(const double ds[3], float radius)
	{
		on_blast_impl(ds, radius);
	}

	// Public entry point for host.cpp's received {"t":"tntplaced"} event.
	void on_player_tnt(int x, int y, int z)
	{
		on_player_block(x, y, z, "minecraft:tnt");
	}

	void on_player_block(int x, int y, int z, const char *identifier)
	{
		if (const auto *definition = block_cargo::find(identifier))
			on_player_block_impl(x, y, z, definition);
	}

	// Public entry point for host.cpp's received {"t":"tntignite"} event (player shot a TNT block).
	void on_player_shot_tnt(int x, int y, int z)
	{
		on_player_shot_impl(x, y, z);
	}

	// Public entry point for host.cpp's received {"t":"tntremoved"} event (the block was primed, broken or
	// blown up outside the bridge): retire its parcel instead of lighting a second TNT from it.
	void on_block_removed(int x, int y, int z)
	{
		on_block_removed_impl(x, y, z);
	}

	// Public entry point for damage.cpp's MC-weapon traces (melee swings, ranged hits) that connected
	// with an armed TNT's parcel/hitbox: ranged fires at once, melee lights the burn.
	bool on_tnt_attack_hit(void *entity, bool ranged)
	{
		std::lock_guard<std::mutex> lock(g_ignitionMutex);
		return on_tnt_attack_hit_locked(entity, ranged);
	}

	void frame(const game::Snapshot &snap)
	{
		install_cargo_hit_hook(); // once: every ammo type's hits on an armed TNT's parcel
		drain_retired_cubes();
		if (!snap.ok || physics::thread_slot() == 0)
		{
			reset_context("snapshot invalid");
			return;
		}
		if (!host::connected() || !host::enabled() || !host::level_ready())
		{
			reset_context("link not ready");
			return;
		}
		const int epoch = host::level_epoch();
		const uintptr_t mgr = manager();
		if (mgr == 0)
		{
			reset_context("cargo manager pointer implausible");
			return;
		}
		if (mgr != g_manager || epoch != g_epoch)
		{
			char why[64];
			std::snprintf(why, sizeof(why), "manager/level changed (epoch %d -> %d)", g_epoch, epoch);
			g_manager = mgr;
			g_epoch = epoch;
			reset_context(why);
		}
		if (g_lastSweep != 0 && GetTickCount64() - g_lastSweep > kResumeGapMs)
			reset_context("sampling gap");
		++g_readyFrame;
		helper_pass(snap); // discover the spawn and run its next-frame rename without waiting four frames
		pump_ignitions(); // only after readiness/context checks: never light stale events during reconnect
		if (++g_frameDiv < kSweepFrameDiv)
			return;
		g_frameDiv = 0;
		monitor_armed_links(snap);
		sweep(snap);
	}

	void overlay()
	{
		ImGui::SeparatorText("Minecraft block cargo");
		ImGui::TextWrapped("%s", g_status);
		ImGui::TextWrapped("Automatic when the Minecraft link and world are ready. Only registered Minecraft helper instances get overrides.");
		for (const auto &d : block_cargo::registry)
			ImGui::Text("%s: helper %u, native damage type %d", d.name, d.helper, block_cargo::native_damage_type(d.properties));

		if (ImGui::CollapsingHeader("How it works"))
		{
			ImGui::TextWrapped(
				"A DS weapon/explosive contents drop (>= %.0f units, on an owned TNT parcel within %.0f m of Sam) lights ONE "
				"Minecraft TNT directly at that cargo; Minecraft's own fuse burns, then it detonates there. Very near blasts "
				"light at once; a parcel absorbs its own blast (%u ms) so it never fires twice.",
				double(tnt_bridge_policy::kMinDropUnits), tnt_bridge_policy::kMaxDistanceM, tnt_bridge_policy::kSelfBlastMs);
			ImGui::TextWrapped("A TNT block YOU placed (build mode) is armed: standing indefinitely. Its helper cargo (DS) "
				"spawns at the block's position and detonates it on a real hit; your attack click or a very close blast works too. "
				"Per-parcel cooldown %u ms, global throttle %u/%u ms.",
				tnt_bridge_policy::kParcelCooldownMs, tnt_bridge_policy::kMaxPrimedPerWindow, tnt_bridge_policy::kWindowMs);
		}
		ImGui::SeparatorText("Activity");
		ImGui::Text("Sweeps %llu | settle %u/%u | tracked %u", g_sweeps, g_settle, tnt_bridge_policy::kBaseSweeps,
			unsigned(g_parcels.size()));
		ImGui::Text("Primed %u | capped %u | cooled %u", g_primed, g_capped, g_cooled);
		ImGui::Text("Voided %u | own blasts ignored %u", g_voided, g_self);
		ImGui::Text("Armed %u | triggered %u | lit %u", unsigned(g_armed.size()), g_armedTripped, g_lit);
		ImGui::Text("Player-placed %u | helpers linked %u | already gone %u", g_playerPlaced, g_helpersLinked, g_blocksGone);
		ImGui::Text("Helpers deleted %u | lost %u", g_helpersDeleted, g_helpersLost);
		if (ImGui::CollapsingHeader("Helper diagnostics"))
		{
			ImGui::TextWrapped("Helpers fixed + 1m hit cube %u; physics setup failed %u; retiring cubes %u",
				g_helpersFixed, g_helperPhysicsFailed, unsigned(g_retiredCubes.size()));
			ImGui::TextWrapped("Helpers given private identities %u  re-asserted %u  picked up %u  reattached on put-down %u%s", g_helpersLabeled,
				g_helpersRelabeled, g_helpersCarried, g_tntRearmed, g_labelBroken ? " (label feature faulted)" : "");
			ImGui::TextWrapped("Placed blocks: the helper cargo is expressed once per block, one spawn at a time; ambiguous "
				"or failed links leave the block armed for attack-click/near-blast only. The helper never chain-primes; its "
				"deletion is attempted once and watched, never retried. Picking the TNT parcel up removes the block; setting "
				"it down re-arms the very same parcel as a block at that spot (true repositioning), and any detonation "
				"removes the TNT record. Context changes end repositioning and orphan unclaimed helpers.");
		}
	}
}
