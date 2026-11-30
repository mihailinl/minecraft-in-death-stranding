# Minecraft block cargo

## Configuration

Edit only `src/block_cargo_registry.h` to add a collidable Minecraft block or
change its helper, literal name/description, or supported property. Rebuild the
add-on with `build.bat`. The Fabric mod reports block identifiers generically;
it does not contain a second registry. Both updated binaries are required for
the generic event protocol (legacy TNT input remains accepted by the add-on).

Current definitions use **Personal** raw-material cargo, not locked mission cargo:

| Block | Name | Helper NameCode | Helper | Property |
|---|---|---:|---|---|
| `minecraft:tnt` | TNT Block | 166116228 | Ceramics (800) | Explosive |
| `minecraft:dirt` | Dirt Block | 1634851470 | Ceramics (80) | None |

Descriptions are exact literals in the registry. `icon = nullptr` deliberately
retains the helper's vanilla icon. TNT now uses `ut_ui_icon_mc_tnt_test` (see below).
`minecraftTnt` selects the existing Minecraft
fuse/attack/detonation behavior independently of the native cargo property.
Ordinary new blocks use `false` and reuse the same cargo lifecycle as Dirt.

## Ownership and lifecycle

The existing `tnt_bridge.cpp` now owns the shared lifecycle: block announcement,
guarded serialized cargo creation, conservative candidate matching, pinned
helper/hitbox, pickup (remove the Minecraft block), transportation, and put-down
(reattach the same cargo record to a newly placed block; never spawn a second
parcel). Spawn matching uses the configured helper and its actual contents
maximum, not a hard-coded Ceramics (160) condition threshold.

Each owned record receives a private `DSGameBaggageListItem` alias. Aliases are
keyed by **source item and block definition**, so two definitions can share a
vanilla helper without sharing display overrides. Name, description and
the supported damage-type byte change; an optional icon uses a private contents
clone. The source objects are never modified.
Native constructed headers and payload reference ownership are preserved.
Aliases are session-rooted, bounded, and reasserted while linked or carried.
Record index, actor and source/alias identity must still match before writes.

Only owned, carried Minecraft TNT enters damage-trigger priming. An ordinary
ceramics parcel with the same NameCode is not Minecraft TNT. Dirt cannot enter
the TNT attack/fuse path. Removing a replacement block at a parcel's former
coordinate does not delete the transported parcel.

## Inspected native properties

Grounded in Workshop v0.1.27 typed DSDC exports of
`ds/catalogue/baggages/baggage_rawmaterial`, `baggage_mission` and
`baggage_mission_1p5`, their English localization, and the local executable:

`ds.exe` SHA-256:
`9d5306d7eb2f5d3135c63accc3e74b8f9b029f9d76112a6aae4a38fdbb4edd2b`

`DSBaggage2_GetContentsDamageType` at RVA `0x2cd1fd0` reads its item
pointer at `+0x28`, then **one byte at item `+0x3c`**. RTTI field metadata at
`0x4dedf40` confirms that offset. This is an enum, not seven independent flags.
The add-on fingerprints the getter and checks the enum metadata before using it.

| Requested property | Implemented native mapping | Asset cross-check |
|---|---|---|
| None | Normal = 0 | ordinary raw materials |
| Fragile | Fragile = 1 | antique art / precision instruments |
| Chilled | Cool = 8 | ice / chilled medicine |
| Explosive | Danger = 3 | antimatter bomb |
| Keep Flat | MustKeepHorizontally = 7 | pizza |
| Do Not Submerge | LivingThing = 6 | vented cryptobiote container descriptions explicitly warn against immersion |
| Keep Warm | **Not implemented** | cold-sensitive medicine/milk use Normal, not a dedicated damage enum |
| Vog-emitting | **Not implemented** | toxic waste uses Normal damage type and a separate ToxicGas case type |

Keep Warm and Vog are recognized configuration options but rejected at compile
time rather than silently mapped to Normal. Vog requires a separate case/hazard
route; the inspected native case getter at `0x2cd1f60` reads item `+0x3b`, and
ToxicGas has enum value 18. Merely writing that field has not been established as
a safe complete gas-property implementation and would also alter case behavior.
Keep Warm's actual damage/HUD route remains unresolved. Neither limitation means
the game lacks these features.

Multiple damage-type properties also fail configuration validation: this direct
enum route cannot encode them simultaneously. Supporting combinations would need
additional, independently inspected engine routes. Thus the full seven-property
configuration requirement is **not yet satisfied**.

## Verification and remaining acceptance

- MSVC x64 builds the add-on through `ds/build.bat`.
- `block_cargo_registry_test.cpp` checks both definitions, supported/unsupported
  mappings, byte-level source immutability and payload preservation, explicit
  Normal for Dirt, owned-record identity, and exclusion of Dirt/vanilla cargo
  from TNT priming. Existing TNT, cargo-spawn and blast-target policy tests pass.
- `mc/gradlew.bat test build` compiles the generic Fabric event path and runs
  the existing Java test suite; that suite does not exercise live cargo pickup.

Live acceptance is still **unverified**: pick up both blocks, transport them,
inspect independent names/descriptions/properties, put them down and pick them
up again, test Minecraft TNT melee/ranged/redstone detonation, and compare
ordinary Ceramics (80)/(800) beside the helpers. In particular, test interaction
between native Danger destruction and Minecraft's detonation path; static tests
do not establish engine event ordering or absence of duplicate blast effects.

Deployment verified on 2026-11-20: both installed binaries were backed up and
replaced while their games were closed, and their SHA-256 hashes match the builds.
DS was relaunched and the installed add-on was observed in its loaded modules.
The Prism instance `Minecraft in Death Stranding` was relaunched and logged
`passthrough loaded`. These checks establish deployment/loading, not the live
cargo acceptance checks above.

Existing lifecycle limits remain: collidable non-host-ground blocks only;
resync scans at most 3000 solid blocks in its requested neighborhood; ambiguous
spawns fail conservatively; executable guards are version-specific; ownership
and aliases are session-local, not a new save/persistence format. Context loss
ends tracking. Reconnection/save-load continuity of carried custom cargo is not
established by this implementation. Native Danger may have additional gameplay
effects beyond the Minecraft fuse, which requires live testing.

## TNT thumbnail test

- Input: a 256×160 RGBA PNG, white artwork with alpha.
- `UiTextureBaseName`: `ut_ui_icon_mc_tnt_test`.
- Inventory/equipment variants under `interface/textures/ds/equip_icons/`:
  `ut_ui_icon_mc_tnt_test_l.core` (256×160), `ut_ui_icon_mc_tnt_test_s.core`
  and `ut_ui_icon_mc_tnt_test_s_out.core` (both 128×80). Each `TextureName`
  is the filename without `.core` and without its leading `u`.
- The first deployment added only
  `interface/textures/ds/content_icons/ut_ui_icon_mc_tnt_test.core`; the user
  observed **NO DATA**. Archive readability did not establish HUD resolution.
  The helper's vanilla `ut_ui_icon_rm_ceramic_small` instead has the above
  equipment-family suffix variants; the second deployment supplies those.
  The unused initial asset is retained, not substituted for these variants.
- The second deployment also still showed **NO DATA** (user report). Merely
  adding packfile entries did not register the files in the native loader's
  asset index: the installed `prefetch/fullgame.prefetch.core` had all vanilla
  controls but none of the four new paths. Native RVA `0x1a90640` queries the
  prefetch map through `0x1a91650`, reloads the list through `0x1a92390` on a
  miss, and fails if the root is still absent. The parser at `0x1a92505` reads
  the serialized Files array into that map; there is no need to renumber its
  existing entries when appending standalone textures.
- The third registration test adds four paths/sizes and four zero-dependency
  lists to that index, preserving every original path, size and dependency
  index. It does not change the icon pixels, basename, private cargo override,
  or spawn-menu code. The serialized index passes typed readback and dependency
  bounds checks; each added UITexture is checked to have no external references.
  `--build-prefetch`, `--stage-prefetch`, and `--verify-stage-prefetch` produce
  `patch-tnt-prefetch-v3.bin`. This replaces only the prefetch resource entry
  while keeping all other original spans and data unchanged.
- `native_prefetch_probe.py <verified DS PID>` checks native resolver code
  fingerprints and reads (without executing or writing remote code) the actual
  loader map at RVA `0x578c9e0`. It validates vanilla controls plus custom path
  keys and file sizes. Native registration is stronger evidence than Workshop
  archive readback but is still not proof that the rendered thumbnail shows TEST.
- Generated asset and reproducible import helpers are under
  `tools/decima-workshop/work/cargo-pipeline/` (Git-ignored, including the proprietary template).
  `encode_test_icon.py` is deliberately limited to this white thumbnail; it rejects
  colored input rather than silently dropping color. BC3 keeps alpha with lossy
  quantization (this input: max error 18/255, mean error 0.319/255).
- Workshop v0.1.27 has an unimplemented/disabled Import Texture action. The helper
  uses its typed DSDC reader/writer and the corresponding Ceramics UITexture
  layout for each size/variant, with fresh object UUIDs. Typed readback checks
  both texture names and pixel bytes. `--build-equip`, `--stage-equip`, and
  `--verify-stage-equip` are the current Java helper operations; the completed
  equipment-only staged archive is `patch-tnt-icons-v2.bin`. Do not replay staging over a
  completed archive: the helper rejects that rather than appending duplicates.
- The asset is added to the game's recognized Patch archive
  `data/59b95a781c9170b0d13773766e27ad90.bin`. Staging preserves all original
  file spans (except an explicitly replaced prefetch entry), copies the compressed prefix byte-for-byte, and repacks only the
  terminal chunk plus the new asset. Verification compares the entire copied
  prefix and the original terminal decompressed data, and reads the new asset back.
- TNT alone clones its `DSGameRawMaterialtListItem` contents (native size 0x50),
  retaining the constructed header and copying payload except String +0x38.
  The native String assign and CRC routines set its icon basename. Constructor,
  destructor, String routines and RTTI offsets are executable-guarded. Localized
  references are retained; ordinary Ceramics and Dirt retain their original contents.
- Visual acceptance remains a manual check: create/pick up a new TNT block and
  inspect its cargo thumbnail for **TEST**. This is not established by compilation,
  archive readback, or plugin-load verification. Existing session-only aliases do
  not make old saved cargo into newly tracked Minecraft TNT.

## Spawn panel context recovery

The live log at 02:18:22 on 2026-11-20 showed the panel permanently blocked by
`Manager, level or player changed`. Such a transition still relinquishes every
old ownership claim, cancels queued input/removal, and never replays an in-flight
native call. It no longer sets the permanent uncertainty lock: a fresh user spawn
request can start on a ready frame. Independent code/ambiguity/deletion-uncertainty
blocks remain intact. Registry regression tests cover relinquishment, exclusion
of old deletion targets, and fresh operation eligibility. Live transition/menu
acceptance remains distinct from those policy tests.
