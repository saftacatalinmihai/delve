/*
 * marshal_raylib_ui.h - Single-header Seduce-inspired radial config UI for Marshal + raylib
 *
 * Usage:
 *   In ONE C file:
 *       #define MARSHAL_RAYLIB_UI_IMPLEMENTATION
 *       #include "marshal_raylib_ui.h"
 *
 *   In any other file:
 *       #include "marshal_raylib_ui.h"
 *
 * Features:
 *   - Dynamic reflection over Marshal's MARSHAL_TYPE_ROOT_STRUCT
 *   - Seduce-style expanding radial dials (angular drag + radius-based precision)
 *   - Editable MIN/MAX satellite radial dials written back live to the Marshal schema
 *   - Radial pie selector for Marshal enums, HSV radial color wheel for float[3] RGB
 *   - Animated boolean orbs and hairline vector text editor
 *   - Hidden-by-default contextual radial pods (Ctrl + Right-Click)
 *   - Right-click command pie (SAVE, LOAD, RESET, SCHEMA, TOGGLE UI)
 */

#ifndef MARSHAL_RAYLIB_UI_H
#define MARSHAL_RAYLIB_UI_H

#include <stdio.h>
#include <stddef.h>
#include <stdbool.h>
#include "raylib.h"
#ifndef MARSHAL_TYPE_ROOT_STRUCT
#include "marshal.h"
#endif

#ifndef MRUI_MAX_MEMBERS
#define MRUI_MAX_MEMBERS 32
#endif

#define MRUI_MAX_WIDGET_SLOTS (MRUI_MAX_MEMBERS * 4)

typedef struct {
    const char        *label;         /* Display title of this contextual target, e.g. "NODE" */
    const char *const *members;       /* Array of Marshal root struct member names to expose */
    int                member_count;
} MarshalUiContextGroup;

typedef struct {
    int     active_widget;            /* member_idx * 4 + sub (0=val, 1=min, 2=max), or -1 */
    int     active_text_member;       /* member_idx currently being typed into, or -1 */
    char    text_buf[256];

    /* Smooth per-widget spring animation state */
    float   hover_anim[MRUI_MAX_WIDGET_SLOTS];
    float   open_anim[MRUI_MAX_WIDGET_SLOTS];

    /* Radial drag tracking */
    float   drag_last_angle;
    float   drag_accum_val;

    /* Right-click command pie */
    bool    pie_open;
    Vector2 pie_pos;
    float   pie_anim;

    /* Ctrl + Right-Click contextual pod */
    int     ctx_group_index;          /* index into user's groups array, or -1 if closed */
    Vector2 ctx_anchor;
    float   ctx_anim;

    /* View toggles */
    bool    ui_visible;               /* Full constellation view (hidden by default; Tab toggles) */
    bool    show_schema_hud;          /* Live Marshal schema + byte size overlay */

    /* Persistence & status toast (stored inline so hot reload dlclose never dangles!) */
    char        config_filename[128];
    char        status_msg[192];
    float       status_timer;
} MarshalUiState;

/* Initialize UI state (hidden by default; config_filename e.g. "demo_config.marshal") */
void mrui_init(MarshalUiState *ui, const char *config_filename);

/* Load saved config from the app directory if present, otherwise call create_default_fn() */
MarshalHandleHeader *mrui_load_or_create(MarshalUiState *ui, MarshalHandleHeader *(*create_default_fn)(void));

/* Set a temporary status message at the top of the viewport */
void mrui_set_status(MarshalUiState *ui, const char *msg);

/* Returns true if either Ctrl key is held */
bool mrui_is_ctrl_down(void);

/*
 * High-level all-in-one per-frame UI pass:
 *   - Handles Tab (toggle full constellation), Esc (dismiss contextual pod),
 *     Ctrl + Right-Click (open contextual pod for hit_test_fn result),
 *     and plain Right-Click (command pie: SAVE / LOAD / RESET / SCHEMA / TOGGLE UI).
 *   - hit_test_fn should return a group index in [0, group_count-1], or -1 for none.
 */
void mrui_update_and_draw(
    MarshalHandleHeader **config_ptr,
    MarshalUiState *ui,
    MarshalHandleHeader *(*reset_fn)(void),
    int (*hit_test_fn)(Vector2 mouse, void *user),
    void *hit_user,
    const MarshalUiContextGroup *groups,
    int group_count,
    int screen_w,
    int screen_h
);

/* Composable lower-level drawing/interaction building blocks */
void mrui_draw_constellation(MarshalHandleHeader *h, MarshalUiState *ui, int sw, int sh);
void mrui_draw_contextual_pod(
    MarshalHandleHeader *h, MarshalUiState *ui,
    int (*hit_test_fn)(Vector2 mouse, void *user), void *hit_user,
    const MarshalUiContextGroup *groups, int group_count,
    int sw, int sh
);
void mrui_draw_ctrl_reticle(Vector2 pos, const char *target_label);
void mrui_draw_schema_hud(MarshalHandleHeader *h, int sw, int sh);
void mrui_draw_command_pie(MarshalHandleHeader **config_ptr, MarshalUiState *ui, MarshalHandleHeader *(*reset_fn)(void));
void mrui_draw_hud_footer(MarshalHandleHeader *h, MarshalUiState *ui, int sw, int sh);

/* Vector drawing helpers */
void mrui_draw_glow_ring(Vector2 c, float r, float thickness, Color col, Color glow);
void mrui_draw_centered_text(const char *txt, float cx, float cy, int font_size, Color col);

#endif /* MARSHAL_RAYLIB_UI_H */

/* ============================================================================
 * IMPLEMENTATION
 * ============================================================================ */
#ifdef MARSHAL_RAYLIB_UI_IMPLEMENTATION

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Seduce-inspired palette */
static const Color MRUI_COL_VOID       = {  10,  13,  19, 255 };
static const Color MRUI_COL_GLASS      = {  16,  22,  32, 210 };
static const Color MRUI_COL_GLASS_HI   = {  24,  34,  50, 235 };
static const Color MRUI_COL_RING_DIM   = {  62,  82, 112, 175 };
static const Color MRUI_COL_CYAN       = {  72, 206, 255, 255 };
static const Color MRUI_COL_CYAN_GLOW  = {  72, 206, 255,  70 };
static const Color MRUI_COL_AMBER      = { 255, 178,  64, 255 };
static const Color MRUI_COL_AMBER_GLOW = { 255, 178,  64,  75 };
static const Color MRUI_COL_TEXT       = { 232, 240, 250, 255 };
static const Color MRUI_COL_TEXT_DIM   = { 128, 148, 176, 255 };
static const Color MRUI_COL_OK         = {  96, 230, 160, 255 };

static float mrui_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float mrui_lerpf(float a, float b, float t)
{
    return a + (b - a) * mrui_clampf(t, 0.0f, 1.0f);
}

static float mrui_angle_diff(float a, float b)
{
    float d = a - b;
    while (d >  PI) d -= 2.0f * PI;
    while (d < -PI) d += 2.0f * PI;
    return d;
}

void mrui_init(MarshalUiState *ui, const char *config_filename)
{
    memset(ui, 0, sizeof(*ui));
    ui->active_widget = -1;
    ui->active_text_member = -1;
    ui->ctx_group_index = -1;
    ui->ui_visible = false;
    ui->show_schema_hud = false;
    snprintf(ui->config_filename, sizeof(ui->config_filename), "%s",
             (config_filename && config_filename[0]) ? config_filename : "config.marshal");
}

MarshalHandleHeader *mrui_load_or_create(MarshalUiState *ui, MarshalHandleHeader *(*create_default_fn)(void))
{
    char cfg_path[512];
    snprintf(cfg_path, sizeof(cfg_path), "%s%s", GetApplicationDirectory(), ui->config_filename);
    if (FileExists(cfg_path))
    {
        MarshalHandleHeader *loaded = marshal_handle_read_file(cfg_path, 8192, MARSHAL_VL_VERIFY);
        if (loaded != NULL)
        {
            mrui_set_status(ui, TextFormat("Loaded <- %s", cfg_path));
            return loaded;
        }
        mrui_set_status(ui, "Saved config invalid, reset to defaults");
    }
    return create_default_fn ? create_default_fn() : NULL;
}

void mrui_set_status(MarshalUiState *ui, const char *msg)
{
    snprintf(ui->status_msg, sizeof(ui->status_msg), "%s", msg ? msg : "");
    ui->status_timer = 3.0f;
}

bool mrui_is_ctrl_down(void)
{
    return IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
}

void mrui_draw_glow_ring(Vector2 c, float r, float thickness, Color col, Color glow)
{
    DrawRing(c, r - thickness * 1.8f, r + thickness * 1.8f, 0.0f, 360.0f, 48, glow);
    DrawRing(c, r - thickness * 0.5f, r + thickness * 0.5f, 0.0f, 360.0f, 48, col);
}

static void mrui_draw_arc_gauge(Vector2 c, float r, float thickness, float start_deg, float end_deg, Color col, Color glow)
{
    if (fabsf(end_deg - start_deg) < 0.2f) return;
    DrawRing(c, r - thickness * 1.8f, r + thickness * 1.8f, start_deg, end_deg, 48, glow);
    DrawRing(c, r - thickness * 0.5f, r + thickness * 0.5f, start_deg, end_deg, 48, col);
}

static void mrui_draw_radial_ticks(Vector2 c, float r_inner, float r_outer, int count, float start_deg, float sweep_deg, Color col)
{
    for (int i = 0; i <= count; i++)
    {
        float t = (count > 0) ? (float)i / (float)count : 0.0f;
        float ang = (start_deg + t * sweep_deg) * DEG2RAD;
        Vector2 p0 = { c.x + cosf(ang) * r_inner, c.y + sinf(ang) * r_inner };
        Vector2 p1 = { c.x + cosf(ang) * r_outer, c.y + sinf(ang) * r_outer };
        DrawLineEx(p0, p1, (i % 4 == 0) ? 1.8f : 1.0f, col);
    }
}

void mrui_draw_centered_text(const char *txt, float cx, float cy, int font_size, Color col)
{
    int tw = MeasureText(txt, font_size);
    DrawText(txt, (int)(cx - tw * 0.5f), (int)(cy - font_size * 0.5f), font_size, col);
}

/* ---------- Marshal live schema range helpers ---------- */

static void mrui_update_range_int32(MarshalHandleHeader *h, uint member_idx, const MarshalStructMember *m, int32 lo, int32 hi)
{
    MarshalStructMember updated = *m;
    updated.has_range = TRUE;
    updated.range.int32_type[0] = lo;
    updated.range.int32_type[1] = hi;
    marshal_struct_member_redefines(h, MARSHAL_TYPE_ROOT_STRUCT, member_idx, NULL, &updated);
}

static void mrui_update_range_real32(MarshalHandleHeader *h, uint member_idx, const MarshalStructMember *m, float lo, float hi)
{
    MarshalStructMember updated = *m;
    updated.has_range = TRUE;
    updated.range.float32_type[0] = lo;
    updated.range.float32_type[1] = hi;
    marshal_struct_member_redefines(h, MARSHAL_TYPE_ROOT_STRUCT, member_idx, NULL, &updated);
}

/* ---------- Seduce-style Radial Widgets ---------- */

static bool mrui_widget_radial_scalar(
    MarshalUiState *ui, int widget_id, Vector2 pos, float base_r,
    const char *label, const char *comment,
    float *value, float min_v, float max_v, float drag_span,
    bool is_int, bool is_satellite
)
{
    Vector2 mouse = GetMousePosition();
    float dist = hypotf(mouse.x - pos.x, mouse.y - pos.y);
    bool is_active = (ui->active_widget == widget_id);
    bool hovered = (ui->active_widget == -1 && !ui->pie_open && dist <= base_r + 5.0f);

    float dt = GetFrameTime();
    ui->hover_anim[widget_id] = mrui_lerpf(ui->hover_anim[widget_id], (hovered || is_active) ? 1.0f : 0.0f, dt * 14.0f);
    ui->open_anim[widget_id]  = mrui_lerpf(ui->open_anim[widget_id], is_active ? 1.0f : 0.0f, dt * 14.0f);

    bool changed = false;

    if (hovered && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
    {
        ui->active_widget = widget_id;
        ui->active_text_member = -1;
        ui->drag_last_angle = atan2f(mouse.y - pos.y, mouse.x - pos.x);
        ui->drag_accum_val  = *value;
        is_active = true;
    }

    if (is_active)
    {
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT))
        {
            if (dist > 10.0f)
            {
                float cur_ang = atan2f(mouse.y - pos.y, mouse.x - pos.x);
                float da = mrui_angle_diff(cur_ang, ui->drag_last_angle);
                ui->drag_last_angle = cur_ang;

                float radius_scale = 75.0f / fmaxf(dist, 55.0f);
                float span = (drag_span > 1e-4f) ? drag_span : fmaxf(max_v - min_v, 1.0f);
                float delta = (da / (1.65f * PI)) * span * radius_scale;
                ui->drag_accum_val = mrui_clampf(ui->drag_accum_val + delta, min_v, max_v);

                float next = is_int ? roundf(ui->drag_accum_val) : ui->drag_accum_val;
                if (fabsf(next - *value) > 1e-5f)
                {
                    *value = next;
                    changed = true;
                }
            }
        }
        else
        {
            ui->active_widget = -1;
            is_active = false;
        }
    }

    if (hovered)
    {
        float wheel = GetMouseWheelMove();
        if (fabsf(wheel) > 0.01f)
        {
            float span = (drag_span > 1e-4f) ? drag_span : fmaxf(max_v - min_v, 1.0f);
            float step = is_int ? 1.0f : span * 0.025f;
            float next = mrui_clampf(*value + wheel * step, min_v, max_v);
            if (is_int) next = roundf(next);
            if (fabsf(next - *value) > 1e-5f)
            {
                *value = next;
                changed = true;
            }
        }
    }

    float norm = (max_v > min_v) ? mrui_clampf((*value - min_v) / (max_v - min_v), 0.0f, 1.0f) : 0.5f;
    float expand_r = is_satellite ? 44.0f : 34.0f;
    float r = base_r + ui->hover_anim[widget_id] * (is_satellite ? 3.0f : 4.0f) + ui->open_anim[widget_id] * expand_r;
    const float start_deg = 135.0f;
    const float sweep_deg = 270.0f;
    float val_deg = start_deg + norm * sweep_deg;

    DrawCircleV(pos, r, is_active ? MRUI_COL_GLASS_HI : MRUI_COL_GLASS);
    DrawRing(pos, r - (is_satellite && !is_active ? 1.4f : 2.0f), r, start_deg, start_deg + sweep_deg, 48, MRUI_COL_RING_DIM);

    if (ui->open_anim[widget_id] > 0.02f)
    {
        Color tick_col = MRUI_COL_RING_DIM;
        tick_col.a = (unsigned char)(190.0f * ui->open_anim[widget_id]);
        int ticks = is_int ? (int)mrui_clampf(max_v - min_v, 4.0f, 24.0f) : 16;
        mrui_draw_radial_ticks(pos, r - 9.0f, r - 2.0f, ticks, start_deg, sweep_deg, tick_col);

        float a0 = start_deg * DEG2RAD;
        float a1 = (start_deg + sweep_deg) * DEG2RAD;
        const char *min_s = is_int ? TextFormat("%.0f", min_v) : TextFormat("%.1f", min_v);
        const char *max_s = is_int ? TextFormat("%.0f", max_v) : TextFormat("%.1f", max_v);
        mrui_draw_centered_text(min_s, pos.x + cosf(a0) * (r + 14.0f), pos.y + sinf(a0) * (r + 14.0f), 11, MRUI_COL_TEXT_DIM);
        mrui_draw_centered_text(max_s, pos.x + cosf(a1) * (r + 14.0f), pos.y + sinf(a1) * (r + 14.0f), 11, MRUI_COL_TEXT_DIM);

        if (is_active)
        {
            DrawLineEx(pos, mouse, 1.2f, MRUI_COL_AMBER_GLOW);
            DrawCircleLines((int)mouse.x, (int)mouse.y, 6.0f, MRUI_COL_AMBER);
            float precision_pct = mrui_clampf((75.0f / fmaxf(dist, 55.0f)) * 100.0f, 10.0f, 100.0f);
            mrui_draw_centered_text(TextFormat("SENS %.0f%%", precision_pct), pos.x, pos.y + r - 15.0f, 10, MRUI_COL_AMBER);
        }
    }

    Color accent = is_active ? MRUI_COL_AMBER : (is_satellite ? (hovered ? MRUI_COL_CYAN : MRUI_COL_RING_DIM) : MRUI_COL_CYAN);
    Color glow   = is_active ? MRUI_COL_AMBER_GLOW : (is_satellite ? (hovered ? MRUI_COL_CYAN_GLOW : (Color){ 0, 0, 0, 0 }) : MRUI_COL_CYAN_GLOW);
    mrui_draw_arc_gauge(pos, r - 1.0f, is_active ? 3.5f : (is_satellite ? 1.8f : 2.5f), start_deg, val_deg, accent, glow);

    if (!is_satellite || is_active || hovered)
    {
        float needle_rad = val_deg * DEG2RAD;
        Vector2 tip = { pos.x + cosf(needle_rad) * (r - 1.0f), pos.y + sinf(needle_rad) * (r - 1.0f) };
        DrawCircleV(tip, is_active ? 4.5f : (is_satellite ? 2.2f : 3.0f), MRUI_COL_TEXT);
    }

    const char *val_str;
    if (is_int)
        val_str = TextFormat("%.0f", *value);
    else if (is_satellite && !is_active)
        val_str = (fabsf(*value) >= 10.0f) ? TextFormat("%.0f", *value) : TextFormat("%.1f", *value);
    else
        val_str = TextFormat("%.2f", *value);

    int font_sz = is_active ? 16 : (is_satellite ? 10 : 13);
    mrui_draw_centered_text(val_str, pos.x, pos.y, font_sz, is_active ? MRUI_COL_AMBER : (is_satellite && !hovered ? MRUI_COL_TEXT_DIM : MRUI_COL_TEXT));

    if (!is_satellite)
    {
        mrui_draw_centered_text(label, pos.x, pos.y + base_r + 24.0f + ui->open_anim[widget_id] * 26.0f, 12,
                                (hovered || is_active) ? MRUI_COL_TEXT : MRUI_COL_TEXT_DIM);
    }
    else if (hovered || is_active)
    {
        mrui_draw_centered_text(label, pos.x, pos.y - r - 11.0f, 10, is_active ? MRUI_COL_AMBER : MRUI_COL_CYAN);
    }

    if (hovered && !is_satellite && comment != NULL && comment[0] != '\0')
        mrui_draw_centered_text(comment, pos.x, pos.y - base_r - 16.0f, 11, MRUI_COL_CYAN);

    return changed;
}

static bool mrui_widget_radial_enum(
    MarshalUiState *ui, int widget_id, Vector2 pos,
    const char *label, char **names, uint count, uint8 *slot
)
{
    if (count == 0) return false;
    Vector2 mouse = GetMousePosition();
    float dist = hypotf(mouse.x - pos.x, mouse.y - pos.y);
    float base_r = 28.0f;
    bool is_active = (ui->active_widget == widget_id);
    bool hovered = (ui->active_widget == -1 && !ui->pie_open && dist <= base_r + 6.0f);

    float dt = GetFrameTime();
    ui->hover_anim[widget_id] = mrui_lerpf(ui->hover_anim[widget_id], (hovered || is_active) ? 1.0f : 0.0f, dt * 14.0f);
    ui->open_anim[widget_id]  = mrui_lerpf(ui->open_anim[widget_id], is_active ? 1.0f : 0.0f, dt * 14.0f);

    bool changed = false;

    if (hovered && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
    {
        ui->active_widget = widget_id;
        ui->active_text_member = -1;
        is_active = true;
    }

    int hovered_slice = -1;
    if (is_active && dist > 18.0f)
    {
        float ang = atan2f(mouse.y - pos.y, mouse.x - pos.x) * RAD2DEG;
        if (ang < 0.0f) ang += 360.0f;
        float slice_deg = 360.0f / (float)count;
        float shifted = fmodf(ang + slice_deg * 0.5f, 360.0f);
        hovered_slice = (int)(shifted / slice_deg) % (int)count;
    }

    if (is_active && IsMouseButtonReleased(MOUSE_BUTTON_LEFT))
    {
        if (hovered_slice >= 0 && (uint8)hovered_slice != *slot)
        {
            *slot = (uint8)hovered_slice;
            changed = true;
        }
        ui->active_widget = -1;
        is_active = false;
    }

    float r = base_r + ui->hover_anim[widget_id] * 4.0f;
    DrawCircleV(pos, r, MRUI_COL_GLASS);
    mrui_draw_glow_ring(pos, r, 2.0f, is_active ? MRUI_COL_AMBER : MRUI_COL_CYAN, is_active ? MRUI_COL_AMBER_GLOW : MRUI_COL_CYAN_GLOW);
    mrui_draw_radial_ticks(pos, r - 6.0f, r, (int)count, 0.0f, 360.0f, MRUI_COL_RING_DIM);

    const char *cur_name = (*slot < count && names[*slot]) ? names[*slot] : "?";
    mrui_draw_centered_text(cur_name, pos.x, pos.y, 11, MRUI_COL_TEXT);
    mrui_draw_centered_text(label, pos.x, pos.y + base_r + 14.0f, 12, hovered ? MRUI_COL_TEXT : MRUI_COL_TEXT_DIM);

    if (ui->open_anim[widget_id] > 0.02f)
    {
        float open = ui->open_anim[widget_id];
        float inner_r = 26.0f * open;
        float outer_r = 88.0f * open;
        float slice_deg = 360.0f / (float)count;

        for (uint i = 0; i < count; i++)
        {
            float a_start = (float)i * slice_deg - slice_deg * 0.5f + 2.5f;
            float a_end   = (float)i * slice_deg + slice_deg * 0.5f - 2.5f;
            bool sel = ((int)i == hovered_slice);
            bool cur = (i == *slot);

            Color fill = sel ? (Color){ 255, 178, 64, 150 } : (cur ? (Color){ 72, 206, 255, 105 } : MRUI_COL_GLASS_HI);
            DrawRing(pos, inner_r, outer_r, a_start, a_end, 20, fill);
            DrawRingLines(pos, inner_r, outer_r, a_start, a_end, 20, sel ? MRUI_COL_AMBER : MRUI_COL_CYAN);

            float mid_rad = ((float)i * slice_deg) * DEG2RAD;
            float lr = (inner_r + outer_r) * 0.52f;
            Vector2 lp = { pos.x + cosf(mid_rad) * lr, pos.y + sinf(mid_rad) * lr };
            mrui_draw_centered_text(names[i], lp.x, lp.y, 12, sel ? MRUI_COL_VOID : MRUI_COL_TEXT);
        }
        if (is_active)
            DrawLineEx(pos, mouse, 1.2f, MRUI_COL_AMBER_GLOW);
    }

    return changed;
}

static bool mrui_widget_radial_color(
    MarshalUiState *ui, int widget_id, Vector2 pos,
    const char *label, float rgb[3]
)
{
    Vector2 mouse = GetMousePosition();
    float dist = hypotf(mouse.x - pos.x, mouse.y - pos.y);
    float base_r = 28.0f;
    bool is_active = (ui->active_widget == widget_id);
    bool hovered = (ui->active_widget == -1 && !ui->pie_open && dist <= base_r + 6.0f);

    float dt = GetFrameTime();
    ui->hover_anim[widget_id] = mrui_lerpf(ui->hover_anim[widget_id], (hovered || is_active) ? 1.0f : 0.0f, dt * 14.0f);
    ui->open_anim[widget_id]  = mrui_lerpf(ui->open_anim[widget_id], is_active ? 1.0f : 0.0f, dt * 14.0f);

    Color cur_col = {
        (unsigned char)(mrui_clampf(rgb[0], 0.0f, 1.0f) * 255.0f),
        (unsigned char)(mrui_clampf(rgb[1], 0.0f, 1.0f) * 255.0f),
        (unsigned char)(mrui_clampf(rgb[2], 0.0f, 1.0f) * 255.0f),
        255
    };
    Vector3 hsv = ColorToHSV(cur_col);
    bool changed = false;

    if (hovered && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
    {
        ui->active_widget = widget_id;
        ui->active_text_member = -1;
        is_active = true;
    }

    float wheel_r = 76.0f;
    if (is_active)
    {
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT))
        {
            float ang = atan2f(mouse.y - pos.y, mouse.x - pos.x) * RAD2DEG;
            if (ang < 0.0f) ang += 360.0f;
            float sat = mrui_clampf(dist / wheel_r, 0.0f, 1.0f);
            float val = (dist > wheel_r + 8.0f) ? mrui_clampf(1.0f - (dist - wheel_r - 8.0f) / 60.0f, 0.25f, 1.0f) : 1.0f;

            Color next_col = ColorFromHSV(ang, sat, val);
            rgb[0] = (float)next_col.r / 255.0f;
            rgb[1] = (float)next_col.g / 255.0f;
            rgb[2] = (float)next_col.b / 255.0f;
            cur_col = next_col;
            hsv = (Vector3){ ang, sat, val };
            changed = true;
        }
        else
        {
            ui->active_widget = -1;
            is_active = false;
        }
    }

    float r = base_r + ui->hover_anim[widget_id] * 4.0f;
    DrawCircleV(pos, r, MRUI_COL_GLASS);
    Color glow = cur_col;
    glow.a = 75;
    DrawCircleV(pos, r - 6.0f, cur_col);
    mrui_draw_glow_ring(pos, r, 2.0f, is_active ? MRUI_COL_AMBER : cur_col, glow);
    mrui_draw_centered_text(label, pos.x, pos.y + base_r + 14.0f + ui->open_anim[widget_id] * 60.0f, 12,
                            (hovered || is_active) ? MRUI_COL_TEXT : MRUI_COL_TEXT_DIM);

    if (ui->open_anim[widget_id] > 0.02f)
    {
        float open = ui->open_anim[widget_id];
        float wr = wheel_r * open;
        DrawCircleV(pos, wr + 10.0f, MRUI_COL_GLASS_HI);

        const int segs = 36;
        const int rings = 4;
        float step = 360.0f / (float)segs;
        for (int s = 0; s < segs; s++)
        {
            float hue = (float)s * step;
            for (int k = 0; k < rings; k++)
            {
                float r0 = (wr * (float)k) / (float)rings;
                float r1 = (wr * (float)(k + 1)) / (float)rings;
                float sat = ((float)k + 0.65f) / (float)rings;
                Color c = ColorFromHSV(hue, sat, 1.0f);
                c.a = (unsigned char)(235.0f * open);
                DrawRing(pos, r0, r1, hue - step * 0.5f, hue + step * 0.5f, 4, c);
            }
        }
        mrui_draw_glow_ring(pos, wr + 2.0f, 1.8f, MRUI_COL_AMBER, MRUI_COL_AMBER_GLOW);

        float h_rad = hsv.x * DEG2RAD;
        Vector2 hp = { pos.x + cosf(h_rad) * hsv.y * wr, pos.y + sinf(h_rad) * hsv.y * wr };
        DrawCircleV(hp, 6.0f, cur_col);
        DrawCircleLines((int)hp.x, (int)hp.y, 7.0f, MRUI_COL_TEXT);
    }

    return changed;
}

static bool mrui_widget_radial_bool(
    MarshalUiState *ui, int widget_id, Vector2 pos,
    const char *label, const char *comment, boolean *val
)
{
    Vector2 mouse = GetMousePosition();
    float dist = hypotf(mouse.x - pos.x, mouse.y - pos.y);
    float base_r = 22.0f;
    bool hovered = (ui->active_widget == -1 && !ui->pie_open && dist <= base_r + 6.0f);

    float dt = GetFrameTime();
    ui->hover_anim[widget_id] = mrui_lerpf(ui->hover_anim[widget_id], hovered ? 1.0f : 0.0f, dt * 14.0f);
    ui->open_anim[widget_id]  = mrui_lerpf(ui->open_anim[widget_id], (*val) ? 1.0f : 0.0f, dt * 14.0f);

    bool changed = false;
    if (hovered && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
    {
        *val = !(*val);
        ui->active_text_member = -1;
        changed = true;
    }

    float r = base_r + ui->hover_anim[widget_id] * 3.5f;
    DrawCircleV(pos, r, MRUI_COL_GLASS);

    Color ring_col = (*val) ? MRUI_COL_CYAN : MRUI_COL_RING_DIM;
    Color glow     = (*val) ? MRUI_COL_CYAN_GLOW : (Color){ 0, 0, 0, 0 };
    mrui_draw_glow_ring(pos, r, hovered ? 2.4f : 1.6f, hovered ? MRUI_COL_AMBER : ring_col, glow);

    float core_r = 5.0f + ui->open_anim[widget_id] * 6.5f;
    if (*val)
        DrawPoly(pos, 4, core_r, 45.0f, MRUI_COL_CYAN);
    else
        DrawPolyLinesEx(pos, 4, core_r, 45.0f, 1.5f, MRUI_COL_RING_DIM);

    mrui_draw_centered_text(label, pos.x, pos.y + base_r + 14.0f, 12, hovered ? MRUI_COL_TEXT : MRUI_COL_TEXT_DIM);
    if (hovered && comment && comment[0])
        mrui_draw_centered_text(comment, pos.x, pos.y - base_r - 15.0f, 11, MRUI_COL_CYAN);

    return changed;
}

static bool mrui_widget_vector_text(
    MarshalUiState *ui, int member_idx, Vector2 pos, float width,
    const char *label, char *current_text, size_t max_len
)
{
    Rectangle box = { pos.x - width * 0.5f, pos.y - 16.0f, width, 32.0f };
    Vector2 mouse = GetMousePosition();
    bool hovered = (ui->active_widget == -1 && !ui->pie_open && CheckCollisionPointRec(mouse, box));
    bool active = (ui->active_text_member == member_idx);
    bool changed = false;

    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
    {
        if (hovered)
        {
            ui->active_text_member = member_idx;
            snprintf(ui->text_buf, sizeof(ui->text_buf), "%s", current_text ? current_text : "");
            active = true;
        }
        else if (active)
        {
            ui->active_text_member = -1;
            active = false;
        }
    }

    if (active)
    {
        size_t len = strlen(ui->text_buf);
        int key = GetCharPressed();
        while (key > 0)
        {
            if (key >= 32 && key <= 125 && len < max_len)
            {
                ui->text_buf[len++] = (char)key;
                ui->text_buf[len] = '\0';
                changed = true;
            }
            key = GetCharPressed();
        }
        if ((IsKeyPressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE)) && len > 0)
        {
            ui->text_buf[--len] = '\0';
            changed = true;
        }
        if (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_ESCAPE))
        {
            ui->active_text_member = -1;
            active = false;
        }
    }

    Color accent = active ? MRUI_COL_AMBER : (hovered ? MRUI_COL_CYAN : MRUI_COL_RING_DIM);
    DrawRectangleRec(box, active ? MRUI_COL_GLASS_HI : MRUI_COL_GLASS);
    DrawLineEx((Vector2){ box.x, box.y + box.height }, (Vector2){ box.x + box.width, box.y + box.height }, active ? 2.0f : 1.2f, accent);
    DrawLineEx((Vector2){ box.x, box.y + 4 }, (Vector2){ box.x, box.y + box.height }, 1.5f, accent);
    DrawLineEx((Vector2){ box.x + box.width, box.y + 4 }, (Vector2){ box.x + box.width, box.y + box.height }, 1.5f, accent);

    const char *disp = active ? ui->text_buf : (current_text ? current_text : "");
    mrui_draw_centered_text(disp, pos.x, pos.y, 16, MRUI_COL_TEXT);
    mrui_draw_centered_text(label, pos.x, pos.y - 25.0f, 11, MRUI_COL_TEXT_DIM);

    if (active && ((int)(GetTime() * 2.2) % 2 == 0))
    {
        int tw = MeasureText(disp, 16);
        DrawLine((int)(pos.x + tw * 0.5f + 3), (int)(pos.y - 9), (int)(pos.x + tw * 0.5f + 3), (int)(pos.y + 9), MRUI_COL_AMBER);
    }

    return changed;
}

/* ---------- Reflected Member Dispatcher ---------- */

static void mrui_draw_member_widget(
    MarshalHandleHeader *h, MarshalUiState *ui,
    MarshalStructMember *members, uint *mc_ptr, uint i,
    Vector2 p, int pass
)
{
    MarshalAccessReturnCode err;
    MarshalStructMember *m = &members[i];
    int wid_val = (int)(i * 4 + 0);
    int wid_min = (int)(i * 4 + 1);
    int wid_max = (int)(i * 4 + 2);

    if ((m->type == MARSHAL_TYPE_INT32 || m->type == MARSHAL_TYPE_REAL32) && m->vector == 1)
    {
        bool is_int = (m->type == MARSHAL_TYPE_INT32);
        float v  = is_int ? (float)marshal_int32_root_get(h, m->name, 0, &err)
                          : marshal_real32_root_get(h, m->name, 0.0f, &err);
        float lo = m->has_range ? (is_int ? (float)m->range.int32_type[0] : m->range.float32_type[0]) : 0.0f;
        float hi = m->has_range ? (is_int ? (float)m->range.int32_type[1] : m->range.float32_type[1]) : 100.0f;

        Vector2 p_min = { p.x - 36.0f, p.y + 27.0f };
        Vector2 p_max = { p.x + 36.0f, p.y + 27.0f };

        if (pass == 0)
        {
            DrawLineEx(p, p_min, 1.0f, (Color){ 58, 78, 108, 120 });
            DrawLineEx(p, p_max, 1.0f, (Color){ 58, 78, 108, 120 });
        }

        bool val_active = (ui->active_widget == wid_val);
        if ((pass == 0 && !val_active) || (pass == 1 && val_active))
        {
            if (mrui_widget_radial_scalar(ui, wid_val, p, 26.0f, m->name, m->comment, &v, lo, hi, hi - lo, is_int, false))
            {
                if (is_int) marshal_int32_root_set(h, m->name, (int32)roundf(v));
                else        marshal_real32_root_set(h, m->name, v);
            }
        }

        float range_span = fmaxf(hi - lo, is_int ? 16.0f : 4.0f);
        float gap = is_int ? 1.0f : 0.05f;
        bool min_active = (ui->active_widget == wid_min);
        if ((pass == 0 && !min_active) || (pass == 1 && min_active))
        {
            float new_lo = lo;
            float soft_min = is_int ? -512.0f : -1000.0f;
            if (mrui_widget_radial_scalar(ui, wid_min, p_min, 14.0f, "MIN", NULL, &new_lo, soft_min, hi - gap, range_span, is_int, true))
            {
                if (is_int)
                {
                    int32 ilo = (int32)roundf(new_lo);
                    int32 ihi = (int32)roundf(hi);
                    mrui_update_range_int32(h, i, m, ilo, ihi);
                    if ((int32)roundf(v) < ilo)
                        marshal_int32_root_set(h, m->name, ilo);
                }
                else
                {
                    mrui_update_range_real32(h, i, m, new_lo, hi);
                    if (v < new_lo)
                        marshal_real32_root_set(h, m->name, new_lo);
                }
                MarshalStructMembersHandle mh;
                marshal_struct_get(h, MARSHAL_TYPE_ROOT_STRUCT, NULL, NULL, NULL, NULL, mc_ptr, &mh);
                if (*mc_ptr > MRUI_MAX_MEMBERS) *mc_ptr = MRUI_MAX_MEMBERS;
                marshal_struct_members(mh, members, *mc_ptr, 0);
                m = &members[i];
                lo = new_lo;
            }
        }

        bool max_active = (ui->active_widget == wid_max);
        if ((pass == 0 && !max_active) || (pass == 1 && max_active))
        {
            float new_hi = hi;
            float soft_max = is_int ? 512.0f : 1000.0f;
            if (mrui_widget_radial_scalar(ui, wid_max, p_max, 14.0f, "MAX", NULL, &new_hi, lo + gap, soft_max, range_span, is_int, true))
            {
                if (is_int)
                {
                    int32 ilo = (int32)roundf(lo);
                    int32 ihi = (int32)roundf(new_hi);
                    mrui_update_range_int32(h, i, m, ilo, ihi);
                    if ((int32)roundf(v) > ihi)
                        marshal_int32_root_set(h, m->name, ihi);
                }
                else
                {
                    mrui_update_range_real32(h, i, m, lo, new_hi);
                    if (v > new_hi)
                        marshal_real32_root_set(h, m->name, new_hi);
                }
                MarshalStructMembersHandle mh;
                marshal_struct_get(h, MARSHAL_TYPE_ROOT_STRUCT, NULL, NULL, NULL, NULL, mc_ptr, &mh);
                if (*mc_ptr > MRUI_MAX_MEMBERS) *mc_ptr = MRUI_MAX_MEMBERS;
                marshal_struct_members(mh, members, *mc_ptr, 0);
            }
        }
    }
    else
    {
        bool is_active = (ui->active_widget == wid_val);
        if ((pass == 0 && is_active) || (pass == 1 && !is_active))
            return;

        if (m->type == MARSHAL_TYPE_REAL32 && m->vector == 3)
        {
            float rgb[3] = { 0.3f, 0.8f, 1.0f };
            marshal_real32_root_vector_get(h, m->name, rgb, 3);
            if (mrui_widget_radial_color(ui, wid_val, p, m->name, rgb))
                marshal_real32_root_vector_set(h, m->name, rgb, 3);
        }
        else if (m->type == MARSHAL_TYPE_BOOLEAN)
        {
            boolean b = marshal_boolean_root_get(h, m->name, FALSE, &err);
            if (mrui_widget_radial_bool(ui, wid_val, p, m->name, m->comment, &b))
                marshal_boolean_root_set(h, m->name, b);
        }
        else if (MARSHAL_TYPE_IS_ENUM(m->type))
        {
            char *ename = NULL;
            char *enames[256] = { 0 };
            MarshalTypeID vt = 0;
            MarshalEnumValueBuffer vb;
            uint ec = marshal_enum_get(h, m->type, &ename, enames, &vt, &vb);
            uint8 slot = marshal_enum_slot_root_get(h, m->name, &err);
            if (mrui_widget_radial_enum(ui, wid_val, p, m->name, enames, ec, &slot))
                marshal_enum_slot_root_set(h, m->name, slot);
        }
        else if (m->type == MARSHAL_TYPE_TEXT)
        {
            char *cur = marshal_text_root_get(h, m->name, "", &err);
            size_t max_len = (m->vector > 1 && m->vector < sizeof(ui->text_buf)) ? (size_t)(m->vector - 1) : 63;
            if (mrui_widget_vector_text(ui, (int)i, p, 300.0f, m->name, cur, max_len))
                marshal_text_root_set(h, m->name, ui->text_buf);
        }
    }
}

/* ---------- Public Composable Views ---------- */

void mrui_draw_constellation(MarshalHandleHeader *h, MarshalUiState *ui, int sw, int sh)
{
    MarshalStructMembersHandle mh;
    MarshalStructMember members[MRUI_MAX_MEMBERS];
    uint mc = 0;
    marshal_struct_get(h, MARSHAL_TYPE_ROOT_STRUCT, NULL, NULL, NULL, NULL, &mc, &mh);
    if (mc > MRUI_MAX_MEMBERS) mc = MRUI_MAX_MEMBERS;
    marshal_struct_members(mh, members, mc, 0);

    Vector2 positions[MRUI_MAX_MEMBERS];
    int left_indices[MRUI_MAX_MEMBERS], right_indices[MRUI_MAX_MEMBERS], text_indices[MRUI_MAX_MEMBERS];
    int n_left = 0, n_right = 0, n_text = 0;

    for (uint i = 0; i < mc; i++)
    {
        if (members[i].type == MARSHAL_TYPE_TEXT)
            text_indices[n_text++] = (int)i;
        else if (members[i].type == MARSHAL_TYPE_BOOLEAN || (members[i].type == MARSHAL_TYPE_REAL32 && members[i].vector > 1))
            right_indices[n_right++] = (int)i;
        else
            left_indices[n_left++] = (int)i;
    }

    for (int k = 0; k < n_left; k++)
    {
        int col = k % 2;
        int row = k / 2;
        int rows = (n_left + 1) / 2;
        float span_y = fminf((float)(sh - 160), (float)rows * 130.0f);
        float start_y = (float)sh * 0.5f - span_y * 0.5f + 36.0f;
        float y = (rows > 1) ? start_y + ((float)row / (float)(rows - 1)) * (span_y - 44.0f) : (float)sh * 0.5f;
        float curve_x = cosf(((y / (float)sh) - 0.5f) * PI) * 14.0f;
        float x = 86.0f + (float)col * 136.0f + curve_x;
        if (col == 1) y += 44.0f;
        positions[left_indices[k]] = (Vector2){ x, y };
    }

    for (int k = 0; k < n_right; k++)
    {
        float span_y = fminf((float)(sh - 220), (float)n_right * 110.0f);
        float start_y = (float)sh * 0.5f - span_y * 0.5f + 20.0f;
        float y = (n_right > 1) ? start_y + ((float)k / (float)(n_right - 1)) * span_y : (float)sh * 0.5f;
        float x = (float)sw - 96.0f - ((k % 2) * 26.0f);
        positions[right_indices[k]] = (Vector2){ x, y };
    }

    for (int k = 0; k < n_text; k++)
        positions[text_indices[k]] = (Vector2){ (float)sw * 0.5f, (float)sh - 56.0f - (float)k * 52.0f };

    for (int k = 0; k + 1 < n_left; k++)
        DrawLineEx(positions[left_indices[k]], positions[left_indices[k + 1]], 1.0f, (Color){ 48, 66, 92, 90 });
    for (int k = 0; k + 1 < n_right; k++)
        DrawLineEx(positions[right_indices[k]], positions[right_indices[k + 1]], 1.0f, (Color){ 48, 66, 92, 90 });

    for (int pass = 0; pass < 2; pass++)
        for (uint i = 0; i < mc; i++)
            mrui_draw_member_widget(h, ui, members, &mc, i, positions[i], pass);
}

void mrui_draw_ctrl_reticle(Vector2 pos, const char *target_label)
{
    mrui_draw_glow_ring(pos, 14.0f, 1.4f, MRUI_COL_CYAN, MRUI_COL_CYAN_GLOW);
    DrawLineEx((Vector2){ pos.x - 20, pos.y }, (Vector2){ pos.x - 10, pos.y }, 1.2f, MRUI_COL_CYAN);
    DrawLineEx((Vector2){ pos.x + 10, pos.y }, (Vector2){ pos.x + 20, pos.y }, 1.2f, MRUI_COL_CYAN);
    DrawLineEx((Vector2){ pos.x, pos.y - 20 }, (Vector2){ pos.x, pos.y - 10 }, 1.2f, MRUI_COL_CYAN);
    DrawLineEx((Vector2){ pos.x, pos.y + 10 }, (Vector2){ pos.x, pos.y + 20 }, 1.2f, MRUI_COL_CYAN);
    if (target_label && target_label[0])
        mrui_draw_centered_text(TextFormat("CTRL+RMB: %s", target_label), pos.x, pos.y - 28.0f, 11, MRUI_COL_CYAN);
}

void mrui_draw_contextual_pod(
    MarshalHandleHeader *h, MarshalUiState *ui,
    int (*hit_test_fn)(Vector2 mouse, void *user), void *hit_user,
    const MarshalUiContextGroup *groups, int group_count,
    int sw, int sh
)
{
    Vector2 mouse = GetMousePosition();

    if (mrui_is_ctrl_down() && IsMouseButtonPressed(MOUSE_BUTTON_RIGHT) &&
        ui->active_widget == -1 && hit_test_fn != NULL && groups != NULL && group_count > 0)
    {
        int g = hit_test_fn(mouse, hit_user);
        if (g >= 0 && g < group_count)
        {
            bool single = (groups[g].member_count == 1);
            ui->ctx_group_index = g;
            float mx = single ? 180.0f : 210.0f;
            float my = single ?  90.0f : 200.0f;
            ui->ctx_anchor = (Vector2){
                mrui_clampf(mouse.x, mx, (float)sw - mx),
                mrui_clampf(mouse.y, my, (float)sh - my)
            };
            ui->ctx_anim = 0.0f;
            ui->active_text_member = -1;
            ui->pie_open = false;
        }
    }

    if (ui->ctx_group_index < 0 || ui->ctx_group_index >= group_count || groups == NULL)
        return;

    if (IsKeyPressed(KEY_ESCAPE) && ui->active_text_member == -1)
    {
        ui->ctx_group_index = -1;
        return;
    }

    ui->ctx_anim = mrui_lerpf(ui->ctx_anim, 1.0f, GetFrameTime() * 14.0f);

    const MarshalUiContextGroup *grp = &groups[ui->ctx_group_index];

    MarshalStructMembersHandle mh;
    MarshalStructMember members[MRUI_MAX_MEMBERS];
    uint mc = 0;
    marshal_struct_get(h, MARSHAL_TYPE_ROOT_STRUCT, NULL, NULL, NULL, NULL, &mc, &mh);
    if (mc > MRUI_MAX_MEMBERS) mc = MRUI_MAX_MEMBERS;
    marshal_struct_members(mh, members, mc, 0);

    uint matched[MRUI_MAX_MEMBERS];
    int n_matched = 0;
    for (int gm = 0; gm < grp->member_count && n_matched < MRUI_MAX_MEMBERS; gm++)
    {
        for (uint i = 0; i < mc; i++)
        {
            if (members[i].name && grp->members[gm] && strcmp(members[i].name, grp->members[gm]) == 0)
            {
                matched[n_matched++] = i;
                break;
            }
        }
    }

    if (n_matched == 0) return;

    bool single_text = (n_matched == 1 && members[matched[0]].type == MARSHAL_TYPE_TEXT);
    float pod_r = single_text ? 185.0f : (n_matched <= 4 ? 148.0f : 162.0f);
    float ring_r = pod_r * 0.72f * ui->ctx_anim;

    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && ui->active_widget == -1 && !ui->pie_open)
    {
        if (single_text)
        {
            Rectangle r = { ui->ctx_anchor.x - 175.0f, ui->ctx_anchor.y - 46.0f, 350.0f, 92.0f };
            if (!CheckCollisionPointRec(mouse, r))
            {
                ui->ctx_group_index = -1;
                ui->active_text_member = -1;
                return;
            }
        }
        else if (hypotf(mouse.x - ui->ctx_anchor.x, mouse.y - ui->ctx_anchor.y) > pod_r + 56.0f)
        {
            ui->ctx_group_index = -1;
            ui->active_text_member = -1;
            return;
        }
    }

    if (single_text)
    {
        Rectangle panel = { ui->ctx_anchor.x - 170.0f, ui->ctx_anchor.y - 42.0f, 340.0f, 84.0f };
        DrawRectangleRec(panel, (Color){ 12, 16, 24, 215 });
        DrawRectangleLinesEx(panel, 1.0f, MRUI_COL_CYAN);
    }
    else
    {
        float bg_r = (pod_r + 36.0f) * ui->ctx_anim;
        DrawCircleV(ui->ctx_anchor, bg_r, (Color){ 11, 15, 22, 205 });
        mrui_draw_glow_ring(ui->ctx_anchor, bg_r, 1.2f, MRUI_COL_RING_DIM, (Color){ 72, 206, 255, 28 });
        DrawCircleLines((int)ui->ctx_anchor.x, (int)ui->ctx_anchor.y, ring_r, (Color){ 48, 66, 92, 110 });
        mrui_draw_centered_text(grp->label ? grp->label : "", ui->ctx_anchor.x, ui->ctx_anchor.y - 6.0f, 12, MRUI_COL_CYAN);
        mrui_draw_centered_text("CONFIG", ui->ctx_anchor.x, ui->ctx_anchor.y + 8.0f, 10, MRUI_COL_TEXT_DIM);
    }

    Vector2 pos[MRUI_MAX_MEMBERS];
    for (int k = 0; k < n_matched; k++)
    {
        if (n_matched == 1)
        {
            pos[k] = ui->ctx_anchor;
        }
        else
        {
            float ang = -PI * 0.5f + ((float)k / (float)n_matched) * 2.0f * PI;
            pos[k] = (Vector2){ ui->ctx_anchor.x + cosf(ang) * ring_r, ui->ctx_anchor.y + sinf(ang) * ring_r };
            DrawLineEx(ui->ctx_anchor, pos[k], 1.0f, (Color){ 52, 72, 102, 85 });
        }
    }

    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < n_matched; k++)
            mrui_draw_member_widget(h, ui, members, &mc, matched[k], pos[k], pass);
}

void mrui_draw_schema_hud(MarshalHandleHeader *h, int sw, int sh)
{
    MarshalStructMembersHandle mh;
    MarshalStructMember members[MRUI_MAX_MEMBERS];
    uint mc = 0;
    marshal_struct_get(h, MARSHAL_TYPE_ROOT_STRUCT, NULL, NULL, NULL, NULL, &mc, &mh);
    if (mc > MRUI_MAX_MEMBERS) mc = MRUI_MAX_MEMBERS;
    marshal_struct_members(mh, members, mc, 0);

    size_t total_bytes = marshal_handle_write_buffer_size(h);
    float w = 310.0f;
    float h_box = 62.0f + (float)mc * 18.0f;
    Rectangle r = { sw - w - 20.0f, sh - h_box - 44.0f, w, h_box };

    DrawRectangleRec(r, MRUI_COL_GLASS_HI);
    DrawRectangleLinesEx(r, 1.0f, MRUI_COL_CYAN);
    DrawText(TextFormat("MARSHAL SCHEMA  (%zu bytes)", total_bytes), (int)r.x + 10, (int)r.y + 10, 12, MRUI_COL_CYAN);
    DrawLine((int)r.x, (int)r.y + 28, (int)(r.x + r.width), (int)r.y + 28, MRUI_COL_RING_DIM);

    for (uint i = 0; i < mc; i++)
    {
        const char *tname = marshal_type_name(h, members[i].type);
        const char *line = (members[i].vector > 1)
            ? TextFormat("  %s %s[%u];", tname ? tname : "?", members[i].name, members[i].vector)
            : TextFormat("  %s %s;", tname ? tname : "?", members[i].name);
        DrawText(line, (int)r.x + 10, (int)r.y + 36 + (int)i * 18, 12, MRUI_COL_TEXT);
    }
}

void mrui_draw_command_pie(MarshalHandleHeader **config_ptr, MarshalUiState *ui, MarshalHandleHeader *(*reset_fn)(void))
{
    if (IsMouseButtonPressed(MOUSE_BUTTON_RIGHT) && !mrui_is_ctrl_down() && ui->active_widget == -1)
    {
        ui->pie_open = true;
        ui->pie_pos  = GetMousePosition();
        ui->pie_anim = 0.0f;
        ui->active_text_member = -1;
    }

    float dt = GetFrameTime();
    ui->pie_anim = mrui_lerpf(ui->pie_anim, ui->pie_open ? 1.0f : 0.0f, dt * 16.0f);
    if (!ui->pie_open && ui->pie_anim < 0.02f) return;

    static const char *actions[5] = { "SAVE", "LOAD", "RESET", "SCHEMA", "TOGGLE UI" };
    const int count = 5;
    float slice_deg = 360.0f / (float)count;

    Vector2 mouse = GetMousePosition();
    float dist = hypotf(mouse.x - ui->pie_pos.x, mouse.y - ui->pie_pos.y);
    int hovered = -1;
    if (ui->pie_open && dist > 20.0f)
    {
        float ang = atan2f(mouse.y - ui->pie_pos.y, mouse.x - ui->pie_pos.x) * RAD2DEG;
        if (ang < 0.0f) ang += 360.0f;
        float shifted = fmodf(ang + slice_deg * 0.5f, 360.0f);
        hovered = (int)(shifted / slice_deg) % count;
    }

    if (ui->pie_open && IsMouseButtonReleased(MOUSE_BUTTON_RIGHT))
    {
        MarshalHandleHeader *h = *config_ptr;
        char cfg_path[512];
        snprintf(cfg_path, sizeof(cfg_path), "%s%s", GetApplicationDirectory(), ui->config_filename);

        switch (hovered)
        {
            case 0: /* SAVE */
                if (marshal_handle_write_to_file(h, cfg_path))
                    mrui_set_status(ui, TextFormat("Saved -> %s", cfg_path));
                else
                    mrui_set_status(ui, TextFormat("Save failed: %s", cfg_path));
                break;
            case 1: /* LOAD */
                if (!FileExists(cfg_path))
                {
                    mrui_set_status(ui, TextFormat("No saved config at %s", cfg_path));
                }
                else
                {
                    MarshalHandleHeader *loaded = marshal_handle_read_file(cfg_path, 8192, MARSHAL_VL_VERIFY);
                    if (loaded != NULL)
                    {
                        marshal_handle_free(h);
                        *config_ptr = loaded;
                        ui->active_widget = -1;
                        ui->active_text_member = -1;
                        mrui_set_status(ui, TextFormat("Loaded <- %s", cfg_path));
                    }
                    else
                    {
                        mrui_set_status(ui, "Saved config failed verification");
                    }
                }
                break;
            case 2: /* RESET */
                if (reset_fn != NULL)
                {
                    marshal_handle_free(h);
                    *config_ptr = reset_fn();
                    ui->active_widget = -1;
                    ui->active_text_member = -1;
                    mrui_set_status(ui, "Reset to default Marshal config");
                }
                break;
            case 3: /* SCHEMA */
                ui->show_schema_hud = !ui->show_schema_hud;
                break;
            case 4: /* TOGGLE UI */
                ui->ui_visible = !ui->ui_visible;
                if (ui->ui_visible) ui->ctx_group_index = -1;
                break;
            default:
                break;
        }
        ui->pie_open = false;
    }

    float open = ui->pie_anim;
    float r_in  = 24.0f * open;
    float r_out = 96.0f * open;

    for (int i = 0; i < count; i++)
    {
        float a0 = (float)i * slice_deg - slice_deg * 0.5f + 2.5f;
        float a1 = (float)i * slice_deg + slice_deg * 0.5f - 2.5f;
        bool sel = (i == hovered);
        Color fill = sel ? (Color){ 255, 178, 64, 175 } : MRUI_COL_GLASS_HI;
        DrawRing(ui->pie_pos, r_in, r_out, a0, a1, 20, fill);
        DrawRingLines(ui->pie_pos, r_in, r_out, a0, a1, 20, sel ? MRUI_COL_AMBER : MRUI_COL_CYAN);

        float mid = ((float)i * slice_deg) * DEG2RAD;
        Vector2 lp = { ui->pie_pos.x + cosf(mid) * (r_in + r_out) * 0.54f,
                       ui->pie_pos.y + sinf(mid) * (r_in + r_out) * 0.54f };
        mrui_draw_centered_text(actions[i], lp.x, lp.y, 11, sel ? MRUI_COL_VOID : MRUI_COL_TEXT);
    }
    DrawCircleV(ui->pie_pos, r_in - 2.0f, MRUI_COL_GLASS);
    mrui_draw_centered_text("CMD", ui->pie_pos.x, ui->pie_pos.y, 10, MRUI_COL_CYAN);
    if (ui->pie_open)
        DrawLineEx(ui->pie_pos, mouse, 1.2f, MRUI_COL_AMBER_GLOW);
}

void mrui_draw_hud_footer(MarshalHandleHeader *h, MarshalUiState *ui, int sw, int sh)
{
    size_t bytes = marshal_handle_write_buffer_size(h);
    DrawText(
        TextFormat("MARSHAL %zu B  |  CTRL+RIGHT-CLICK ELEMENT: CONTEXT CONFIG  |  RIGHT-CLICK: CMD PIE  |  TAB: ALL CONFIG", bytes),
        18, sh - 22, 12, MRUI_COL_TEXT_DIM
    );
    DrawText(TextFormat("%d FPS", GetFPS()), sw - 68, 16, 14, MRUI_COL_TEXT_DIM);

    if (ui->status_timer > 0.0f)
    {
        ui->status_timer -= GetFrameTime();
        mrui_draw_centered_text(ui->status_msg, (float)sw * 0.5f, 64.0f, 14, MRUI_COL_OK);
    }
}

void mrui_update_and_draw(
    MarshalHandleHeader **config_ptr,
    MarshalUiState *ui,
    MarshalHandleHeader *(*reset_fn)(void),
    int (*hit_test_fn)(Vector2 mouse, void *user),
    void *hit_user,
    const MarshalUiContextGroup *groups,
    int group_count,
    int screen_w,
    int screen_h
)
{
    if (IsKeyPressed(KEY_TAB) && ui->active_text_member == -1)
    {
        ui->ui_visible = !ui->ui_visible;
        if (ui->ui_visible) ui->ctx_group_index = -1;
    }

    if (ui->ui_visible)
        mrui_draw_constellation(*config_ptr, ui, screen_w, screen_h);
    else
        mrui_draw_contextual_pod(*config_ptr, ui, hit_test_fn, hit_user, groups, group_count, screen_w, screen_h);

    if (mrui_is_ctrl_down() && ui->active_widget == -1 && !ui->pie_open &&
        hit_test_fn != NULL && groups != NULL && group_count > 0)
    {
        Vector2 m = GetMousePosition();
        int g = hit_test_fn(m, hit_user);
        if (g >= 0 && g < group_count)
            mrui_draw_ctrl_reticle(m, groups[g].label);
    }

    if (ui->show_schema_hud)
        mrui_draw_schema_hud(*config_ptr, screen_w, screen_h);

    mrui_draw_command_pie(config_ptr, ui, reset_fn);
    mrui_draw_hud_footer(*config_ptr, ui, screen_w, screen_h);
}

#endif /* MARSHAL_RAYLIB_UI_IMPLEMENTATION */
