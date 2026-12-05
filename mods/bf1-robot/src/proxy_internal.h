// Shared internal declarations for the modular BF1BOT dinput8 proxy (v3.5-r2 / Phase 0)
#ifndef BF1BOT_PROXY_INTERNAL_H
#define BF1BOT_PROXY_INTERNAL_H

#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <math.h>
#include <wchar.h>
#include <errno.h>

#define PATH_CAP 32768
#define MAXPATCH 512
#define MAXLEN 96

typedef uintptr_t Addr;
typedef struct { float x, y, z; } SpotVec;

typedef struct {
  unsigned int rva;
  unsigned char expect[MAXLEN];
  unsigned char before[MAXLEN];
  unsigned char mask[MAXLEN];    /* 1 = must match, 0 = wildcard */
  unsigned char repl[MAXLEN];
  unsigned char hasrepl[MAXLEN]; /* 1 = replace with repl, 0 = keep */
  int len;
  char why[160];
  int applied;
} PATCH;

typedef struct {
  BYTE *addr;
  DWORD prior;
} WritablePage;

/* Generic x64 RIP-local veneer hook descriptor (copied to a near RX relay page). */
typedef struct {
  unsigned rva;
  unsigned len;
  unsigned feature;
  const char *expect;
  const BYTE *code;
  const BYTE *end;
  const BYTE *slots;
  Addr fn;
  unsigned continuation[3];
  BYTE applied[16];
} VeneerHook;

typedef struct {
  const char *name;
  VeneerHook *hooks;
  unsigned count;
  unsigned active_mask;
  Addr mod;
  BYTE *relay;
} VeneerHookGroup;

/* Generic 5-byte CALL rel32 hook descriptor (dispatched via 16-byte near RX relay stub). */
typedef struct {
  unsigned rva;
  unsigned feature;
  const char *expect;
  Addr fn;
  BYTE applied[5];
} CallHook;

typedef struct {
  const char *name;
  CallHook *hooks;
  unsigned count;
  unsigned active_mask;
  Addr mod;
  BYTE *relay;
} CallHookGroup;

/* Native 20-byte per-bot input command written to BF1 engine right after 0x133FC8. */
typedef struct {
  float move_forward;
  float move_strafe;
  float yaw;
  float pitch;
  uint8_t fire;
  uint8_t reload;
  uint8_t zoom_ads;
  uint8_t sprint;
} BotInputCmd;
_Static_assert(sizeof(BotInputCmd) == 20, "native BotInputCmd layout");

/* Centralized runtime settings parsed from bf1bot_tweaks.ini. */
typedef struct {
  unsigned grenade_base_cooldown_pct;
  unsigned grenade_dense_contact_ms;
  bool enable_passenger_approach;
  bool enable_driver_takeover;
  unsigned driver_takeover_delay_ms;
  bool enable_vehicle_unstuck;
  bool enable_ops_frontline_fix;
  /* Director Batch 1 realism toggles & parameters ([director] section). */
  bool enable_kit_balance;
  bool enable_two_stage_revive;
  bool enable_squad_revive_priority;
  bool enable_at_grenade_priority;
  bool enable_defender_balance;
  bool enable_charge_waves;
  unsigned charge_wave_duration_s;
  unsigned charge_wave_cooldown_s;
  /* Director Batch 2 realism toggles & parameters ([director] section). */
  bool enable_contextual_throwables;
  bool enable_squad_delayed_info;
  unsigned squad_info_max_delay_ms;
  /* Director Batch 3 realism toggles & parameters ([director] section). */
  bool enable_squad_vibe;
  unsigned rookie_panic_duration_s;
  unsigned rookie_panic_cooldown_s;
  bool enable_player_commands;
  /* Director Batch 4 extended tuning & combat realism ([director] section). */
  unsigned squad_rookie_pct;
  unsigned squad_veteran_pct;
  unsigned rookie_acc_factor_pct;
  unsigned regular_acc_factor_pct;
  unsigned veteran_acc_factor_pct;
  unsigned panic_fire_chance_pct;
  unsigned kit_assault_pct;
  unsigned kit_medic_pct;
  unsigned kit_support_pct;
  unsigned kit_scout_pct;
  unsigned kit_tolerance_pct;
  unsigned attacker_aggression_pct;
  bool enable_combat_realism;
  bool enable_smoke_accuracy;
  unsigned smoke_hold_fire_m;
  unsigned smoke_accuracy_factor_pct;
  bool enable_lifecycle_accuracy;
  unsigned acc_assault_pct;
  unsigned acc_medic_pct;
  unsigned acc_support_pct;
  unsigned acc_scout_pct;
  unsigned shock_time_min_ms;
  unsigned shock_time_max_ms;
  unsigned max_turn_deg_per_tick;
} TweaksConfig;

/* Known BF1OFFLINE.exe and bf1bot.dll RVAs shared across feature modules. */
enum {
  GAME_CONTEXT=0x39c92e0, SERVER_WORLD=0x39c92e8, PLAYER_VT=0x2b4c5c0, SOLDIER_VT=0x2c6f538,
  VEHICLE_VT=0x2b49d30, SOLDIER_HP_VT=0x2cc9230, VEHICLE_HP_VT=0x2cda528,
  VEHICLE_HP=0xd2f760, FIND_COMPONENT=0xd7fb90, SPOT_TYPEINFO=0x3ea5830,
  SPOT_TYPEDATA=0x3ea57c0, SPOT_COMPONENT_VT=0x2cbcae8, ACTIVE_SPOT=0x153dc00,
  NATIVE_SEAT_ENTER=0xd461d0,
  MOD_COMBAT=0x629f50, MOD_TICK=0xcb08f8, MOD_GENERATION=0xcb0908,
  MOD_SOLDIER_COUNT=0xb7f8a8, MOD_SOLDIER_ROWS=0xb80ca0,
  MOD_LOCAL_ID=0xe7a308, MOD_SCAN=0x66e60, MOD_RAY=0x80780, MOD_CACHED_RAY=0xc7390,
  MOD_VEHICLE=0x104060, MOD_FIXED_KIND=0xaaf40, MOD_SIGHT_DEFERRED=0x7edfb6,
  MOD_WORLD=0xbadbe8, MOD_ROSTER_COUNT=0xbadc18, MOD_ROSTER_PTRS=0xbb1c00,
  MOD_GAME_MODE=0x7edff8, MOD_GAME_BASE=0xeca360,
  /* Director / Batch 1+ verified RVAs (docs/audit/前置调查表单.md) */
  GAME_SQUAD_OFF_PTR=0x3482988,
  GAME_FN_INPUT_ENABLE=0x61b74e0, GAME_FN_INPUT_BUTTON=0x61d3b70,
  MOD_GOALS_TABLE=0x3145a0, MOD_GOALS_COUNT=0x7f3898,
  MOD_NAV_TABLE=0x32fff0, MOD_GRENADE_TABLE=0x684710,
  MOD_INPUT_TABLE=0xbb27f0,
  MOD_SUPPORT_TABLE=0xd9c010, MOD_DOWNED_TABLE=0xde4730, MOD_DOWNED_COUNT=0xde7700,
  MOD_EQUIP_SLOTS=0xeb5540, MOD_KIT_CLASSES=0xebf810,
  MOD_FN_KIT_SELECT=0x7c710, MOD_FN_BALLISTIC=0xa3ca0, MOD_FN_GRENADE_CLASSIFY=0xa4010,
  MOD_FN_EQUIP_CLASSIFY=0xa8f90, MOD_FN_CHAT_CMD=0xb6320,
  MOD_FN_REACHABLE=0xd2720, MOD_FN_FOOT_POINT=0xd47b0, MOD_FN_REVIVE_PLAN=0xf3d10,
  MOD_FN_BIPOD=0xf7dc0, MOD_FN_GRENADE_UPDATE=0x11cb90, MOD_FN_SUPPORT_UPDATE=0x11e3d0,
  MOD_FN_AIM_ERROR=0x13b0e0, MOD_FN_SOLDIER_POS=0xf3220,
  /* Batch 4 verified RVAs (squad order targets, transform, native_damage log site) */
  MOD_ORDER_TARGETS=0x8f5550, MOD_SQUAD_ANCHORS=0x8f5750,
  MOD_FN_TRANSFORM=0x762c0, MOD_FN_LOG_ORIG=0xc57e0, MOD_FN_SQUAD_OBJ=0x136ab0,
  /* Weapon pool filter & active-slot enforcement verified RVAs (FUN_1800f63c0, 0xAABD0, 0xA8DC0) */
  MOD_SEMI_AUTO_FLAGS=0xeb5440, MOD_FN_ACTIVE_WEAPON=0xaabd0,
  MOD_FN_STRSTR=0x19c068, MOD_FN_STRCMP=0x1d2370,
  GAME_WEAPON_SLOT0_HASH=0x33ebbc13u, GAME_WEAPON_SLOT1_HASH=0x33ebbc10u
};

typedef struct {
  Addr entity, seats;
  unsigned count, team;
  BYTE transform[0x38];
  SpotVec pos;
  BYTE reserved[0x24];
  char model[0xc0];
} CrewSnapshot;
_Static_assert(offsetof(CrewSnapshot, pos) == 0x50 && offsetof(CrewSnapshot, model) == 0x80,
               "native vehicle snapshot layout");

typedef Addr (*CrewRead)(Addr);
typedef BYTE (*CrewPredicate)(Addr);
typedef unsigned (*CrewClass)(const char *, const char *);
typedef BYTE (*NativeSeatEnter)(Addr, Addr, unsigned);

typedef struct {
  uint32_t team;
  BYTE valid, non_base, pad[2];
  float front_distance;
  uint32_t nearby, pending, recent;
} OpsPoint;
_Static_assert(sizeof(OpsPoint) == 24, "native spawn row stride");

enum { R2_TAKEOVER, R2_PROMOTE, R2_UNSTUCK, R2_SPAWN, R2_REPUSH, R2_NSTATS };
enum { V35_FEAT_TAKEOVER = 1u, V35_FEAT_UNSTUCK = 2u, V35_FEAT_OPS = 4u };

/* Shared paths and module handles (owned by hook_util.c / loader.c). */
extern HMODULE g_self;
extern Addr spot_game;
extern WCHAR g_selfpath[PATH_CAP];
extern WCHAR g_exepath[PATH_CAP];
extern WCHAR g_modpath[PATH_CAP];
extern WCHAR g_logpath[PATH_CAP];
extern WCHAR g_patchpath[PATH_CAP];
extern WCHAR g_spotpath[PATH_CAP];
extern WCHAR g_tweakpath[PATH_CAP];
extern WCHAR g_temp_log[PATH_CAP];
extern TweaksConfig g_tweaks;
extern WritablePage g_patch_pages[2 * MAXPATCH];

/* Logging & testable clock (hook_util.c). */
void plog(const char *fmt, ...);
typedef ULONGLONG (*ProxyClockFn)(void);
ULONGLONG proxy_now_ms(void);
void proxy_set_clock(ProxyClockFn fn);

/* Safe memory, PE, geometry, and INI helpers (hook_util.c). */
bool read_exact(const void *addr, void *out, SIZE_T length);
bool mapped_pe(HMODULE m, IMAGE_NT_HEADERS64 *nt);
bool spot_read(Addr a, void *out, SIZE_T length);
Addr spot_ptr(Addr a);
uint32_t spot_int(Addr a);
bool spot_bytes(Addr a, const void *expected, size_t n);
bool spot_executable(Addr address);
float distance_xz2(SpotVec a, SpotVec b);
unsigned ini_read_uint(const WCHAR *ini, const WCHAR *section, const WCHAR *key,
                       unsigned fallback, long minimum, long maximum);
bool ini_read_bool(const WCHAR *ini, const WCHAR *section, const WCHAR *key, bool fallback);
void tweaks_load(const WCHAR *ini, TweaksConfig *out);

/* Page protection & near RX relay / Veneer hook utilities (hook_util.c). */
bool allow_page(WritablePage *list, unsigned *n, BYTE *page, SIZE_T page_size);
bool restore_pages(WritablePage *pages, unsigned n, SIZE_T page_size);
unsigned char *alloc_near_relay(Addr base);
bool veneer_install_group(VeneerHookGroup *group, Addr mod, unsigned mask);
void veneer_watchdog_group(const VeneerHookGroup *group);
bool call_hook_install_group(CallHookGroup *group, Addr mod, unsigned mask);
void call_hook_watchdog_group(const CallHookGroup *group);

/* Patcher lifecycle (patcher.c). */
bool patch_preflight(HMODULE m, DWORD size, PATCH *p);
bool patch_commit(HMODULE mod);
void do_patch_work(HMODULE m);

/* Feature: Native ActiveSpot (feat_spot.c). */
void spot_load_config(const WCHAR *ini);
void spot_install(HMODULE mod);
void spot_watchdog(void);

/* Feature: Vehicle approach, driver takeover & unstuck (feat_vehicle.c). */
typedef struct { Addr world, vehicle, seats; ULONGLONG seen, human_at, vacant_at, retry_at; } SeatGrace;
extern SeatGrace seat_grace[64];
extern Addr repair_mod;
extern unsigned repair_delay_ms;
extern bool repair_takeover;
SeatGrace *seat_state(const CrewSnapshot *v, ULONGLONG now);
void vehicle_install(HMODULE mod);
void vehicle_watchdog(void);
void observe_driver(Addr driver, const CrewSnapshot *v, const BYTE *frame);
BYTE repair_wait_crew(const CrewSnapshot *v, unsigned team);
BYTE promote_to_driver(const CrewSnapshot *v, Addr player, ULONGLONG now, NativeSeatEnter enter);
BYTE repair_promote(unsigned bot, const CrewSnapshot *v, Addr player);
void repair_takeover_count(unsigned confirmed, unsigned vehicle_class);
uint64_t repair_drive(BYTE *r, unsigned bot, float throttle, float steer);

/* Feature: Operations / Breakthrough frontline fix (feat_ops.c). */
int repair_spawn(const OpsPoint *points, const Addr *entities, unsigned n, int selected);
void repair_repush(unsigned bot, unsigned native_try, const SpotVec *pos, unsigned kind);

/* Feature: v3.5 Veneer hook coordinator & telemetry (feat_v35.c). */
extern volatile LONG repair_counts[R2_NSTATS];
void repair_metric(unsigned field);
void v35_install(HMODULE mod);
void v35_watchdog(void);
void v35_summary(void);
bool v35_active(void);

/* Feature: Battlefield-Director Batch 1 (feat_kit.c, feat_revive.c, feat_grenade.c, feat_director.c). */
enum {
  DIR_STAT_KIT_REBALANCE,
  DIR_STAT_REVIVE_CANCEL_FIRE,
  DIR_STAT_REVIVE_COMMIT_LOCK,
  DIR_STAT_SQUAD_REVIVE_PREF,
  DIR_STAT_GREN_SUPPRESS_ARMOR_FRAG,
  DIR_STAT_GREN_AT_ALLOW,
  DIR_STAT_WAVE_TRIGGERS,
  DIR_STAT_CONSERVATIVE_TICKS,
  DIR_STAT_SURGE_TICKS,
  DIR_STAT_GREN_REVIVE_SMOKE,
  DIR_STAT_GREN_OBJ_THROW,
  DIR_STAT_GREN_COVER_THROW,
  DIR_STAT_SQ_EVT_QUEUED,
  DIR_STAT_SQ_EVT_DELIVERED,
  DIR_STAT_SQ_LEADER_INVESTIGATE,
  DIR_STAT_ROOKIE_PANIC_TRIGGERS,
  DIR_STAT_ROOKIE_PANIC_SHOTS,
  DIR_STAT_PLAYER_CMD_SUPPLY,
  DIR_STAT_PLAYER_CMD_TACTICAL,
  DIR_STAT_COMBAT_SHOTS,
  DIR_STAT_COMBAT_HITS,
  DIR_STAT_SMOKE_CLOUDS,
  DIR_STAT_SMOKE_HOLD_FIRE,
  DIR_STAT_SMOKE_PENALTY,
  DIR_STAT_SHOCK_HOLD,
  DIR_STAT_TURN_CLAMPED,
  DIR_STAT_WEP_FILTERED,
  DIR_STAT_WEP_SLOT_SWITCH,
  DIR_STAT_COUNT
};
enum {
  DIR_FEAT_KIT      = 1u << 0,
  DIR_FEAT_REVIVE   = 1u << 1,
  DIR_FEAT_GRENADE  = 1u << 2,
  DIR_FEAT_DIRECTOR = 1u << 3,
  DIR_FEAT_SQUAD    = 1u << 4,
  DIR_FEAT_COMMANDS = 1u << 5,
  DIR_FEAT_COMBAT   = 1u << 6,
  DIR_FEAT_WEAPONS  = 1u << 7
};

extern Addr director_mod;
void director_metric(unsigned field);
void weapon_pool_clear(void);
bool weapon_pool_add(const char *id);
unsigned weapon_pool_load(const WCHAR *ini);
unsigned weapon_pool_count(void);
bool weapon_pool_is_disabled(const char *asset_or_id);
uint32_t weapon_pool_eval_slot_switch(bool slot0_ok, bool slot1_ok, bool slot2_ok, bool slot5_ok,
                                      int active_slot, bool *out_blocked);
const char *director_hook_equip_filter(const char *asset_path, const char *needle);
int director_hook_mortar_presel(const char *asset_path, const char *target);
void weapon_pool_enforce_active(uint32_t bot, Addr soldier, BotInputCmd *cmd);
uint32_t director_read_squad_id(Addr player, uint32_t bot_idx);
uint32_t kit_balance_choose(const uint32_t counts[4], uint32_t fallback_pref, uint32_t seed);
uint32_t kit_balance_choose_weighted(const uint32_t counts[4], const uint32_t weights[4],
                                     uint32_t tol_pct, uint32_t fallback_pref, uint32_t seed);
uint32_t director_hook_kit_select(Addr player, uint32_t bot, Addr kit_obj, uint32_t pref_class);

typedef enum {
  REVIVE_STAGE_NONE = 0,
  REVIVE_STAGE_ASSESSING = 1,
  REVIVE_STAGE_COMMITTED = 2
} ReviveStage;

typedef enum {
  REVIVE_ACT_PASS = 0,
  REVIVE_ACT_CANCEL_THREAT = 1,
  REVIVE_ACT_LOCK_COMMITTED = 2
} ReviveAction;

typedef struct {
  Addr soldier;
  Addr target_soldier;
  float last_hp;
  uint64_t last_dmg_tick;
  uint8_t stage;
} ReviveBotState;

typedef struct {
  float commit_dist_m;
  float threat_dist_m;
  uint64_t under_fire_ticks;
} RevivePolicy;

ReviveAction revive_evaluate_step(ReviveBotState *st, Addr soldier, Addr target_soldier,
                                  uint64_t tick, float hp, bool has_los_enemy, float enemy_dist,
                                  float corpse_dist, uint32_t native_stage, const RevivePolicy *pol);
void director_revive_post_plan(void);
uint8_t director_hook_support_update(Addr player, uint32_t bot, const float *my_pos, float dt,
                                     uint8_t has_enemy, void *cmd, uint8_t has_nav, float nav_yaw);

typedef enum {
  GREN_CTX_NONE = 0,
  GREN_CTX_REVIVE_SMOKE = 1,
  GREN_CTX_OBJECTIVE_APPROACH = 2,
  GREN_CTX_ENEMY_COVER = 3
} GrenadeContext;

bool grenade_should_allow(uint32_t gtype, bool is_armor, bool has_los, float dist,
                          bool in_charge_wave, bool at_priority_enabled);
GrenadeContext grenade_plan_context(uint32_t gtype, bool is_reviving, float corpse_dist,
                                    bool has_obj, bool obj_hostile, float obj_dist,
                                    bool has_recent_cover, float cover_dist,
                                    uint64_t cover_age_ticks, bool friendly_near_target,
                                    bool in_wave);
SpotVec grenade_compute_throw_point(GrenadeContext ctx, uint32_t gtype, SpotVec my_pos,
                                    SpotVec anchor_pos, uint32_t bot_seed);
bool director_grenade_try_revive_smoke(Addr player, uint32_t bot, const float *my_pos,
                                       SpotVec corpse_pos, Addr target_soldier,
                                       BotInputCmd *cmd);
uint8_t director_hook_grenade_update(Addr player, uint32_t bot, const float *my_pos, float dt,
                                     uint8_t has_target, const float *target_pos, void *cmd,
                                     uint8_t is_armor);

/* Feature: Batch 2 Delayed Intra-Squad Info & Leader Investigation (feat_squad.c). */
typedef enum {
  SQ_EVT_NONE = 0,
  SQ_EVT_MATE_KILLED = 1,
  SQ_EVT_HELP_SUPPLY = 2,
  SQ_EVT_ORDER = 3,
  SQ_EVT_LEADER_KILLED = 4
} SquadEventKind;

typedef struct {
  SquadEventKind kind;
  uint8_t team;
  uint8_t squad_id;
  uint16_t source_bot;
  SpotVec pos;
  ULONGLONG created_ms;
  ULONGLONG deliver_at_ms;
} SquadEvent;

#define SQUAD_EVENT_QUEUE_CAP 128

typedef struct {
  SquadEvent items[SQUAD_EVENT_QUEUE_CAP];
  unsigned count;
} SquadEventQueue;

uint32_t squad_event_delay_ms(SquadEventKind kind, float dist_m, uint32_t max_delay_ms,
                              uint32_t seed);
bool squad_queue_push(SquadEventQueue *q, const SquadEvent *ev);
unsigned squad_queue_pop_ready(SquadEventQueue *q, ULONGLONG now_ms, SquadEvent *out,
                               unsigned max_out);
bool squad_leader_can_investigate(bool is_alive, bool in_vehicle, bool in_combat, bool in_revive,
                                  float dist_m);
void squad_poll_tick(uint32_t generation, ULONGLONG now_ms);
void squad_notify_help_event(uint32_t bot, SpotVec pos);
uint8_t squad_query_custom_nav(uint32_t bot, SpotVec my_pos, float *out_xyz,
                               uint32_t *out_serial);

/* Feature: Batch 3 squad_vibe (G4-1 veteran/regular/rookie & G4-2 30s rookie panic). */
typedef enum {
  VIBE_REGULAR = 0,
  VIBE_VETERAN = 1,
  VIBE_ROOKIE  = 2
} BotVibeRole;

BotVibeRole squad_assign_vibe(bool is_leader, uint32_t generation, uint32_t team,
                              uint32_t squad_id, uint32_t bot);
BotVibeRole squad_assign_vibe_pct(bool is_leader, uint32_t generation, uint32_t team,
                                  uint32_t squad_id, uint32_t bot,
                                  uint32_t rookie_pct, uint32_t veteran_pct);
float squad_vibe_aim_scale(BotVibeRole role, bool is_panicking);
bool squad_apply_vibe_input(BotInputCmd *cmd, BotVibeRole role, bool is_panicking,
                            bool in_contact, uint64_t tick, uint32_t bot);
bool squad_apply_vibe_input_pct(BotInputCmd *cmd, BotVibeRole role, bool is_panicking,
                                bool in_contact, uint64_t tick, uint32_t bot,
                                uint32_t panic_fire_pct);
BotVibeRole squad_get_bot_vibe(uint32_t bot);
bool squad_bot_is_panicking(uint32_t bot, ULONGLONG now_ms);

/* Feature: Batch 3 Player Commands (G2-1 supply <=2 nearest & G2-3 tactical rally, feat_commands.c). */
typedef enum {
  PCMD_NONE = 0,
  PCMD_MEDIC = 1,
  PCMD_AMMO = 2,
  PCMD_ATTACK = 3,
  PCMD_RETREAT = 4,
  PCMD_SUPPORT = 5
} PlayerCmdKind;

typedef struct {
  uint32_t bot;
  float dist_m;
  bool same_squad;
  bool eligible;
} CmdCandidate;

PlayerCmdKind player_cmd_parse(const char *text);
bool player_cmd_is_commorose(const char *text);
unsigned player_cmd_select_responders(const CmdCandidate *cands, unsigned count,
                                      PlayerCmdKind kind, uint32_t *out_bots, unsigned max_out);
uint8_t director_hook_chat_cmd(void *ctx, Addr mgr, const char *text);
uint8_t commands_query_custom_nav(uint32_t bot, SpotVec my_pos, float *out_xyz,
                                  uint32_t *out_serial);
void commands_boost_support_if_assigned(uint32_t bot, SpotVec my_pos);
void commands_poll_tick(uint32_t generation, ULONGLONG now_ms);

typedef struct {
  uint8_t valid;
  int32_t owner;
  float progress;
  SpotVec pos;
} DirectorObjSample;

typedef struct {
  uint32_t generation;
  bool initialized;
  bool wave_active;
  SpotVec wave_pos;
  ULONGLONG wave_end_ms;
  ULONGLONG cooldown_until_ms;
  unsigned waves_triggered;
  unsigned warmup_samples;
  DirectorObjSample prev[64];
  unsigned prev_count;
  ULONGLONG team_casualty_ms[3];
} DirectorState;

bool director_update_objectives(DirectorState *st, uint32_t generation, ULONGLONG now_ms,
                                const DirectorObjSample *samples, unsigned count,
                                unsigned wave_duration_s, unsigned wave_cooldown_s,
                                unsigned max_waves);
bool director_bot_in_wave(const DirectorState *st, SpotVec pos, float radius_m);
bool director_pos_in_wave(SpotVec pos);
void director_apply_input_pacing(BotInputCmd *cmd, bool is_attacker, bool in_wave,
                                 bool recent_casualty, bool in_contact,
                                 bool defender_balance_enabled);
void director_apply_input_pacing_ex(BotInputCmd *cmd, bool is_attacker, bool in_wave,
                                    bool recent_casualty, bool in_contact,
                                    bool defender_balance_enabled,
                                    unsigned attacker_aggression_pct);
float director_aim_error_scale(bool is_attacker, bool is_defender, bool in_wave,
                               bool defender_balance_enabled);

/* Feature: Batch 4 Combat Realism (2.1 smoke, 2.2 lifecycle acc, 2.3 shock_time, 2.4 turn limit). */
typedef struct {
  bool active;
  SpotVec pos;
  float radius_m;
  ULONGLONG created_ms;
  ULONGLONG expires_ms;
} SmokeCloud;

#define COMBAT_MAX_SMOKES 32

typedef struct {
  bool in_smoke;
  bool hold_fire;
  float error_mult;
} SmokeEval;

void combat_smoke_register(SpotVec pos, ULONGLONG now_ms, float radius_m, ULONGLONG duration_ms);
SmokeEval combat_eval_smoke_against_list(const SmokeCloud *clouds, unsigned count, ULONGLONG now_ms,
                                         SpotVec shooter_pos, SpotVec target_pos,
                                         float hold_fire_m);
SmokeEval combat_eval_smoke(SpotVec shooter_pos, SpotVec target_pos, ULONGLONG now_ms);
float combat_lifecycle_aim_scale(uint32_t shots, uint32_t hits, float target_acc);
bool combat_shape_lifecycle_error(float *err_yaw, float *err_pitch, float dist,
                                  uint32_t shots, uint32_t hits, float target_acc,
                                  uint32_t seed_window);
bool combat_apply_smoke_dispersion(float *err_yaw, float *err_pitch, uint8_t *ready_flag,
                                   float dist, float smoke_factor, uint32_t seed_window);
float combat_shock_time_sec(BotVibeRole vibe, unsigned min_ms, unsigned max_ms, uint32_t seed);
bool combat_clamp_turn_angles(float *yaw, float *pitch, float prev_yaw, float prev_pitch,
                              float max_deg_per_tick, uint8_t *fire_flag);
void combat_poll_fast_tick(ULONGLONG now_ms);
void combat_poll_tick(uint32_t generation, ULONGLONG now_ms);
void combat_post_aim_error(uint32_t bot, void *state, Addr enemy_soldier, uint8_t visible,
                           float dist, float *out_err);
void combat_apply_turn_clamp(uint32_t bot, Addr soldier, BotInputCmd *cmd);
void combat_record_bot_hit(uint32_t shooter_bot, int32_t victim);
void director_hook_native_damage(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                 uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
                                 uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16);

void director_install(HMODULE mod);
void director_watchdog(void);
void director_summary(void);
bool director_active(void);

#endif /* BF1BOT_PROXY_INTERNAL_H */
