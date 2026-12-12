#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>
#include "common.h"

#define VIDEO_W 640
#define VIDEO_H 368
#define VIDEO_FPS 30

// --- Internal Historical Playback Controller ---
struct HistoryPlaybackCtrl {
    DataStructureType ds_type;
    const char *ds_name;
    const char *file_prefix;

    // Operation History
    HistoryOp ops[MAX_HISTORY_OPS];
    int op_count;
    GMutex lock;

    // Background Generation State
    guint64 current_version;
    guint64 generated_version;
    gboolean is_generating;
    gboolean pending_regen;
    char active_mp4_path[512];
    char reader_mp4_path[512];

    // Media Foundation Source Reader & Frame State for Playback
    IMFSourceReader *reader;
    unsigned char *frame_bgra; // VIDEO_W * VIDEO_H * 4
    gboolean has_valid_video;
    gboolean is_playing;
    guint playback_timer_id;
    gint64 current_pos_100ns;
    gint64 duration_100ns;
    gboolean suppress_seek_signal;

    // GTK UI Widgets
    GtkWidget *video_area;
    GtkWidget *play_pause_btn;
    GtkWidget *replay_btn;
    GtkWidget *regen_btn;
    GtkWidget *progress_scale;
    GtkWidget *time_label;
    GtkWidget *video_status_label;
    GtkWidget *op_count_label;
    GtkWidget *history_list_box;
    GtkWidget *history_scroll;
};

// Track all controllers for cleanup on exit
static struct HistoryPlaybackCtrl *g_all_ctrls[10];
static int g_ctrl_count = 0;
static GOnce g_mf_once = G_ONCE_INIT;

static gpointer init_mf_once(gpointer data) {
    (void)data;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    return NULL;
}

static void ensure_mf_initialized(void) {
    g_once(&g_mf_once, init_mf_once, NULL);
}

static inline UINT64 pack_u32_pair(UINT32 hi, UINT32 lo) {
    return ((UINT64)hi << 32) | (UINT64)lo;
}

static double ease_in_out(double t) {
    if (t < 0.0) return 0.0;
    if (t > 1.0) return 1.0;
    return t * t * (3.0 - 2.0 * t);
}

// ============================================================================
// SIMULATION STRUCTURES FOR STEP-BY-STEP VIDEO RENDERING
// ============================================================================

typedef struct {
    int items[MAX_HISTORY_OPS];
    int count;
    int highlight_idx;
} SimList;

typedef struct SimAvl {
    int data;
    struct SimAvl *left;
    struct SimAvl *right;
    int height;
    double x, y;
    double prev_x, prev_y;
} SimAvl;

typedef struct {
    int buckets[HASH_SIZE][64];
    int counts[HASH_SIZE];
    int found_bucket;
    int found_val;
} SimHash;

// --- SimAvl helpers ---
static int sim_avl_h(SimAvl *n) { return n ? n->height : 0; }
static int sim_avl_max(int a, int b) { return (a > b) ? a : b; }
static SimAvl* sim_avl_new(int d) {
    SimAvl *n = (SimAvl*)calloc(1, sizeof(SimAvl));
    n->data = d;
    n->height = 1;
    return n;
}
static void sim_avl_free(SimAvl *n) {
    if (!n) return;
    sim_avl_free(n->left);
    sim_avl_free(n->right);
    free(n);
}
static SimAvl* sim_avl_clone(SimAvl *n) {
    if (!n) return NULL;
    SimAvl *c = sim_avl_new(n->data);
    c->height = n->height;
    c->x = n->x; c->y = n->y;
    c->prev_x = n->prev_x; c->prev_y = n->prev_y;
    c->left = sim_avl_clone(n->left);
    c->right = sim_avl_clone(n->right);
    return c;
}
static SimAvl* sim_avl_find(SimAvl *n, int d) {
    while (n) {
        if (d == n->data) return n;
        n = (d < n->data) ? n->left : n->right;
    }
    return NULL;
}
static SimAvl* sim_avl_rrot(SimAvl *y) {
    SimAvl *x = y->left;
    SimAvl *T2 = x->right;
    x->right = y; y->left = T2;
    y->height = sim_avl_max(sim_avl_h(y->left), sim_avl_h(y->right)) + 1;
    x->height = sim_avl_max(sim_avl_h(x->left), sim_avl_h(x->right)) + 1;
    return x;
}
static SimAvl* sim_avl_lrot(SimAvl *x) {
    SimAvl *y = x->right;
    SimAvl *T2 = y->left;
    y->left = x; x->right = T2;
    x->height = sim_avl_max(sim_avl_h(x->left), sim_avl_h(x->right)) + 1;
    y->height = sim_avl_max(sim_avl_h(y->left), sim_avl_h(y->right)) + 1;
    return y;
}
static int sim_avl_bal(SimAvl *n) { return n ? sim_avl_h(n->left) - sim_avl_h(n->right) : 0; }

static SimAvl* sim_avl_ins(SimAvl *n, int d, int *rot_out) {
    if (!n) return sim_avl_new(d);
    if (d < n->data) n->left = sim_avl_ins(n->left, d, rot_out);
    else if (d > n->data) n->right = sim_avl_ins(n->right, d, rot_out);
    else return n;

    n->height = 1 + sim_avl_max(sim_avl_h(n->left), sim_avl_h(n->right));
    int bal = sim_avl_bal(n);
    if (bal > 1 && d < n->left->data) { if (rot_out) *rot_out = 1; return sim_avl_rrot(n); }
    if (bal < -1 && d > n->right->data) { if (rot_out) *rot_out = 2; return sim_avl_lrot(n); }
    if (bal > 1 && d > n->left->data) { if (rot_out) *rot_out = 3; n->left = sim_avl_lrot(n->left); return sim_avl_rrot(n); }
    if (bal < -1 && d < n->right->data) { if (rot_out) *rot_out = 4; n->right = sim_avl_rrot(n->right); return sim_avl_lrot(n); }
    return n;
}

static SimAvl* sim_avl_min(SimAvl *n) {
    while (n && n->left) n = n->left;
    return n;
}

static SimAvl* sim_avl_del(SimAvl *root, int d, int *rot_out) {
    if (!root) return NULL;
    if (d < root->data) root->left = sim_avl_del(root->left, d, rot_out);
    else if (d > root->data) root->right = sim_avl_del(root->right, d, rot_out);
    else {
        if (!root->left || !root->right) {
            SimAvl *temp = root->left ? root->left : root->right;
            if (!temp) { temp = root; root = NULL; }
            else *root = *temp;
            free(temp);
        } else {
            SimAvl *temp = sim_avl_min(root->right);
            root->data = temp->data;
            root->right = sim_avl_del(root->right, temp->data, rot_out);
        }
    }
    if (!root) return NULL;
    root->height = 1 + sim_avl_max(sim_avl_h(root->left), sim_avl_h(root->right));
    int bal = sim_avl_bal(root);
    if (bal > 1 && sim_avl_bal(root->left) >= 0) { if (rot_out) *rot_out = 1; return sim_avl_rrot(root); }
    if (bal > 1 && sim_avl_bal(root->left) < 0) { if (rot_out) *rot_out = 3; root->left = sim_avl_lrot(root->left); return sim_avl_rrot(root); }
    if (bal < -1 && sim_avl_bal(root->right) <= 0) { if (rot_out) *rot_out = 2; return sim_avl_lrot(root); }
    if (bal < -1 && sim_avl_bal(root->right) > 0) { if (rot_out) *rot_out = 4; root->right = sim_avl_rrot(root->right); return sim_avl_lrot(root); }
    return root;
}

static void sim_avl_layout(SimAvl *root, double x, double y, double h_spacing, double v_spacing) {
    if (!root) return;
    root->x = x;
    root->y = y;
    if (root->left) sim_avl_layout(root->left, x - h_spacing, y + v_spacing, h_spacing * 0.52, v_spacing);
    if (root->right) sim_avl_layout(root->right, x + h_spacing, y + v_spacing, h_spacing * 0.52, v_spacing);
}

static void sim_avl_sync_prev(SimAvl *curr, SimAvl *prev_tree) {
    if (!curr) return;
    SimAvl *old = sim_avl_find(prev_tree, curr->data);
    if (old) {
        curr->prev_x = old->x;
        curr->prev_y = old->y;
    } else {
        curr->prev_x = curr->x;
        curr->prev_y = curr->y - 45.0;
    }
    sim_avl_sync_prev(curr->left, prev_tree);
    sim_avl_sync_prev(curr->right, prev_tree);
}

// ============================================================================
// CAIRO FRAME RENDERING FOR HISTORICAL PLAYBACK VIDEO
// ============================================================================

static void draw_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

static void draw_badge_above(cairo_t *cr, double cx, double y, const char *text, double r, double g, double b) {
    cairo_text_extents_t ext;
    cairo_set_font_size(cr, 10.0);
    cairo_text_extents(cr, text, &ext);
    double bw = ext.width + 12.0;
    double bh = 16.0;
    double bx = cx - bw / 2.0;
    double by = y - bh;

    cairo_set_source_rgb(cr, r, g, b);
    draw_rounded_rect(cr, bx, by, bw, bh, 4.0);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
    cairo_move_to(cr, cx - ext.width / 2.0, by + 11.5);
    cairo_show_text(cr, text);
    cairo_set_font_size(cr, 13.0);
}

static void draw_video_hud(
    cairo_t *cr,
    const char *ds_name,
    int step_idx,
    int total_steps,
    const HistoryOp *op,
    double overall_progress,
    int phase_mode // 0=Initial, 1=Op, 2=Final
) {
    // Background gradient matching app canvas
    cairo_pattern_t *pat = cairo_pattern_create_linear(0.0, 0.0, 0.0, VIDEO_H);
    cairo_pattern_add_color_stop_rgb(pat, 0.0, 0.96, 0.97, 0.98);
    cairo_pattern_add_color_stop_rgb(pat, 1.0, 0.90, 0.92, 0.94);
    cairo_set_source(cr, pat);
    cairo_paint(cr);
    cairo_pattern_destroy(pat);

    // Top Header Bar
    cairo_set_source_rgb(cr, 0.173, 0.243, 0.314); // #2c3e50
    cairo_rectangle(cr, 0, 0, VIDEO_W, 38);
    cairo_fill(cr);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);

    // DS Badge
    cairo_set_source_rgb(cr, 0.204, 0.596, 0.859); // #3498db
    draw_rounded_rect(cr, 10, 6, 130, 26, 4);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_set_font_size(cr, 12.0);
    cairo_text_extents_t ext;
    cairo_text_extents(cr, ds_name, &ext);
    cairo_move_to(cr, 10 + (130 - ext.width) / 2.0, 23.5);
    cairo_show_text(cr, ds_name);

    // Right side step counter
    char step_buf[128];
    if (phase_mode == 0) {
        snprintf(step_buf, sizeof(step_buf), "Step 0 / %d  |  Initial State", total_steps);
    } else if (phase_mode == 2) {
        snprintf(step_buf, sizeof(step_buf), "Step %d / %d  |  Current State", total_steps, total_steps);
    } else if (op) {
        snprintf(step_buf, sizeof(step_buf), "Op #%d / %d  |  Time: %s", step_idx, total_steps, op->timestamp);
    }
    cairo_set_source_rgb(cr, 0.925, 0.941, 0.945);
    cairo_text_extents(cr, step_buf, &ext);
    cairo_move_to(cr, VIDEO_W - ext.width - 14, 23.5);
    cairo_show_text(cr, step_buf);

    // Operation Sub-banner
    double br = 0.204, bg = 0.286, bb = 0.369;
    char banner_text[180];
    if (phase_mode == 0) {
        br = 0.498; bg = 0.549; bb = 0.553;
        snprintf(banner_text, sizeof(banner_text), "Initial State: Empty %s (Before Operations)", ds_name);
    } else if (phase_mode == 2) {
        br = 0.153; bg = 0.682; bb = 0.376;
        snprintf(banner_text, sizeof(banner_text), "Current State Reached (%d Operation%s Completed)",
                 total_steps, total_steps == 1 ? "" : "s");
    } else if (op) {
        if (op->op_type == OP_LL_DEL_HEAD || op->op_type == OP_LL_DEL_TAIL || op->op_type == OP_LL_DEL_POS ||
            op->op_type == OP_STACK_POP || op->op_type == OP_QUEUE_DEQUEUE || op->op_type == OP_AVL_DELETE) {
            br = 0.753; bg = 0.224; bb = 0.169; // Red
        } else if (op->op_type == OP_LL_SEARCH || op->op_type == OP_HASH_SEARCH ||
                   op->op_type == OP_STACK_PEEK || op->op_type == OP_QUEUE_PEEK) {
            br = 0.827; bg = 0.329; bb = 0.000; // Amber/Orange
        } else {
            br = 0.153; bg = 0.682; bb = 0.376; // Green
        }
        snprintf(banner_text, sizeof(banner_text), "Operation #%d: %s", step_idx, op->desc);
    }

    cairo_set_source_rgba(cr, br, bg, bb, 0.14);
    cairo_rectangle(cr, 0, 38, VIDEO_W, 30);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, br, bg, bb);
    cairo_set_font_size(cr, 13.0);
    cairo_text_extents(cr, banner_text, &ext);
    cairo_move_to(cr, (VIDEO_W - ext.width) / 2.0, 58.0);
    cairo_show_text(cr, banner_text);

    // Bottom Footer & Overall Timeline Progress Bar
    cairo_set_source_rgb(cr, 0.173, 0.243, 0.314);
    cairo_rectangle(cr, 0, VIDEO_H - 26, VIDEO_W, 26);
    cairo_fill(cr);

    // Legend dots
    cairo_set_font_size(cr, 10.5);
    cairo_set_source_rgb(cr, 0.18, 0.80, 0.44);
    cairo_arc(cr, 16, VIDEO_H - 13, 4.5, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.92, 0.94, 0.95);
    cairo_move_to(cr, 25, VIDEO_H - 9);
    cairo_show_text(cr, "Inserted / Found");

    cairo_set_source_rgb(cr, 0.91, 0.30, 0.24);
    cairo_arc(cr, 132, VIDEO_H - 13, 4.5, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.92, 0.94, 0.95);
    cairo_move_to(cr, 141, VIDEO_H - 9);
    cairo_show_text(cr, "Deleted");

    cairo_set_source_rgb(cr, 0.95, 0.61, 0.07);
    cairo_arc(cr, 202, VIDEO_H - 13, 4.5, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.92, 0.94, 0.95);
    cairo_move_to(cr, 211, VIDEO_H - 9);
    cairo_show_text(cr, "Active / Search");

    // Progress Track on Bottom Right
    double bar_x = 320, bar_y = VIDEO_H - 17, bar_w = 305, bar_h = 8;
    cairo_set_source_rgb(cr, 0.10, 0.15, 0.20);
    draw_rounded_rect(cr, bar_x, bar_y, bar_w, bar_h, 4);
    cairo_fill(cr);

    if (overall_progress > 0.0) {
        if (overall_progress > 1.0) overall_progress = 1.0;
        cairo_set_source_rgb(cr, 0.204, 0.596, 0.859);
        draw_rounded_rect(cr, bar_x, bar_y, bar_w * overall_progress, bar_h, 4);
        cairo_fill(cr);
    }
}

// --- 1. Linked List Frame Renderer ---
static void render_ll_frame(cairo_t *cr, const SimList *prev_s, const SimList *curr_s, const HistoryOp *op, double p) {
    double e = ease_in_out(p);
    int max_n = (prev_s->count > curr_s->count) ? prev_s->count : curr_s->count;

    // Auto-scale horizontally if list has many nodes
    double scale = 1.0;
    double base_w = 54.0, base_h = 42.0, space = 38.0;
    double total_needed = 110.0 + (max_n + 1) * (base_w + space) + 30.0;
    if (total_needed > VIDEO_W) {
        scale = (double)(VIDEO_W - 20) / total_needed;
        if (scale < 0.52) scale = 0.52;
    }

    cairo_save(cr);
    if (scale < 1.0) {
        cairo_translate(cr, 10.0, (VIDEO_H / 2.0 + 10.0) * (1.0 - scale));
        cairo_scale(cr, scale, scale);
    }

    double x = 95.0, y = 205.0;
    cairo_text_extents_t ext;
    char buf[32];

    // Draw HEAD ->
    cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
    cairo_set_line_width(cr, 2.0);
    cairo_set_font_size(cr, 13.0);
    cairo_text_extents(cr, "HEAD", &ext);
    cairo_move_to(cr, x - 52 - ext.width, y + ext.height / 2.0);
    cairo_show_text(cr, "HEAD");

    cairo_move_to(cr, x - 44, y);
    cairo_line_to(cr, x, y);
    cairo_move_to(cr, x - 8, y - 5);
    cairo_line_to(cr, x, y);
    cairo_line_to(cr, x - 8, y + 5);
    cairo_stroke(cr);

    // Determine operation animation details
    int ins_idx = -1;
    int del_idx = -1;
    if (op) {
        if (op->op_type == OP_LL_INS_HEAD) ins_idx = 0;
        else if (op->op_type == OP_LL_INS_TAIL) ins_idx = curr_s->count - 1;
        else if (op->op_type == OP_LL_INS_POS) ins_idx = op->aux - 1;
        else if (op->op_type == OP_LL_DEL_HEAD) del_idx = 0;
        else if (op->op_type == OP_LL_DEL_TAIL) del_idx = prev_s->count - 1;
        else if (op->op_type == OP_LL_DEL_POS) del_idx = op->aux - 1;
    }

    const SimList *draw_list = curr_s;
    if (del_idx >= 0 && p < 0.5) {
        draw_list = prev_s;
    }

    if (draw_list->count == 0) {
        cairo_set_source_rgb(cr, 0.5, 0.5, 0.5);
        cairo_rectangle(cr, x, y - base_h / 2.0, base_w, base_h);
        cairo_stroke(cr);
        cairo_text_extents(cr, "NULL", &ext);
        cairo_move_to(cr, x + (base_w - ext.width) / 2.0, y + ext.height / 2.0);
        cairo_show_text(cr, "NULL");
        cairo_restore(cr);
        return;
    }

    double step_w = base_w + space;
    for (int i = 0; i < draw_list->count; i++) {
        double nx = x + i * step_w;
        double ny = y;
        double fill_r = 1.0, fill_g = 1.0, fill_b = 1.0;
        double txt_r = 0.0, txt_g = 0.0, txt_b = 0.0;
        const char *badge = NULL;
        double br = 0.15, bg = 0.68, bb = 0.38;

        if (ins_idx >= 0) {
            if (i == ins_idx) {
                ny = y - 68.0 * (1.0 - e);
                fill_r = 0.18; fill_g = 0.80; fill_b = 0.44;
                txt_r = 1.0; txt_g = 1.0; txt_b = 1.0;
                badge = "NEW";
            } else if (i > ins_idx) {
                nx -= step_w * (1.0 - e);
            }
        } else if (del_idx >= 0) {
            if (p < 0.5) {
                double dp = ease_in_out(p / 0.5);
                if (i == del_idx) {
                    ny = y - 62.0 * dp;
                    fill_r = 0.91; fill_g = 0.30; fill_b = 0.24;
                    txt_r = 1.0; txt_g = 1.0; txt_b = 1.0;
                    badge = "DELETE";
                    br = 0.85; bg = 0.20; bb = 0.18;
                }
            } else {
                double dp = ease_in_out((p - 0.5) / 0.5);
                if (i >= del_idx) {
                    nx += step_w * (1.0 - dp);
                }
            }
        } else if (op && op->op_type == OP_LL_SEARCH) {
            int target_steps = (op->found && op->aux > 0) ? op->aux : draw_list->count;
            if (p < 0.65 && target_steps > 0) {
                int scan_i = (int)((p / 0.65) * target_steps);
                if (scan_i >= target_steps) scan_i = target_steps - 1;
                if (i == scan_i) {
                    fill_r = 0.95; fill_g = 0.61; fill_b = 0.07;
                    txt_r = 1.0; txt_g = 1.0; txt_b = 1.0;
                    badge = "SCAN";
                    br = 0.90; bg = 0.50; bb = 0.05;
                }
            } else if (op->found && i == (op->aux - 1)) {
                fill_r = 0.2; fill_g = 0.8; fill_b = 0.2;
                txt_r = 1.0; txt_g = 1.0; txt_b = 1.0;
                badge = "FOUND";
            }
        } else if (!op && draw_list->highlight_idx == i) {
            fill_r = 0.2; fill_g = 0.8; fill_b = 0.2;
            txt_r = 1.0; txt_g = 1.0; txt_b = 1.0;
        }

        // Node box
        cairo_set_source_rgb(cr, fill_r, fill_g, fill_b);
        cairo_rectangle(cr, nx, ny - base_h / 2.0, base_w, base_h);
        cairo_fill(cr);

        cairo_set_source_rgb(cr, 0, 0, 0);
        cairo_rectangle(cr, nx, ny - base_h / 2.0, base_w, base_h);
        cairo_stroke(cr);

        // Node value
        cairo_set_source_rgb(cr, txt_r, txt_g, txt_b);
        snprintf(buf, sizeof(buf), "%d", draw_list->items[i]);
        cairo_text_extents(cr, buf, &ext);
        cairo_move_to(cr, nx + (base_w - ext.width) / 2.0, ny + ext.height / 2.0);
        cairo_show_text(cr, buf);

        if (badge) {
            draw_badge_above(cr, nx + base_w / 2.0, ny - base_h / 2.0 - 4.0, badge, br, bg, bb);
        }

        // Outgoing arrow
        cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
        cairo_move_to(cr, nx + base_w, ny);
        cairo_line_to(cr, nx + base_w + space, y);
        cairo_move_to(cr, nx + base_w + space - 8, y - 5);
        cairo_line_to(cr, nx + base_w + space, y);
        cairo_line_to(cr, nx + base_w + space - 8, y + 5);
        cairo_stroke(cr);

        // NULL box after last node
        if (i == draw_list->count - 1) {
            double null_x = nx + step_w;
            cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
            cairo_rectangle(cr, null_x, y - base_h / 2.0, base_w, base_h);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
            cairo_rectangle(cr, null_x, y - base_h / 2.0, base_w, base_h);
            cairo_stroke(cr);
            cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
            cairo_text_extents(cr, "NULL", &ext);
            cairo_move_to(cr, null_x + (base_w - ext.width) / 2.0, y + ext.height / 2.0);
            cairo_show_text(cr, "NULL");
        }
    }

    cairo_restore(cr);
}

// --- 2. Stack Frame Renderer ---
static void render_stack_frame(cairo_t *cr, const SimList *prev_s, const SimList *curr_s, const HistoryOp *op, double p) {
    double e = ease_in_out(p);
    const SimList *draw_s = (op && op->op_type == OP_STACK_POP && p < 0.5) ? prev_s : curr_s;

    int max_n = draw_s->count + 1;
    double nw = 96.0, nh = 34.0, gap = 14.0;
    double avail_h = VIDEO_H - 110.0;
    double needed_h = max_n * (nh + gap);
    double scale = 1.0;
    if (needed_h > avail_h) {
        scale = avail_h / needed_h;
        if (scale < 0.5) scale = 0.5;
    }

    cairo_save(cr);
    if (scale < 1.0) {
        cairo_translate(cr, VIDEO_W / 2.0 * (1.0 - scale), 82.0 * (1.0 - scale));
        cairo_scale(cr, scale, scale);
    }

    double x = VIDEO_W / 2.0 - nw / 2.0;
    double y_top = 86.0;
    cairo_text_extents_t ext;
    char buf[32];

    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_set_line_width(cr, 2.0);
    cairo_set_font_size(cr, 13.0);

    // TOP indicator
    cairo_text_extents(cr, "TOP", &ext);
    cairo_move_to(cr, x - ext.width - 14, y_top + nh / 2.0 + 4);
    cairo_show_text(cr, "TOP");
    cairo_move_to(cr, x - 10, y_top + nh / 2.0);
    cairo_line_to(cr, x, y_top + nh / 2.0);
    cairo_stroke(cr);

    if (draw_s->count == 0) {
        cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
        cairo_rectangle(cr, x, y_top, nw, nh);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
        cairo_rectangle(cr, x, y_top, nw, nh);
        cairo_stroke(cr);
        cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
        cairo_text_extents(cr, "NULL", &ext);
        cairo_move_to(cr, x + (nw - ext.width) / 2.0, y_top + (nh + ext.height) / 2.0);
        cairo_show_text(cr, "NULL");
        cairo_restore(cr);
        return;
    }

    double step_h = nh + gap;
    for (int i = 0; i < draw_s->count; i++) {
        double nx = x;
        double ny = y_top + i * step_h;
        double fr = 1.0, fg = 1.0, fb = 1.0;
        double tr = 0.0, tg = 0.0, tb = 0.0;
        const char *badge = NULL;
        double br = 0.15, bg = 0.68, bb = 0.38;

        if (op && op->op_type == OP_STACK_PUSH) {
            if (i == 0) {
                nx = x - 130.0 * (1.0 - e);
                fr = 0.18; fg = 0.80; fb = 0.44;
                tr = 1.0; tg = 1.0; tb = 1.0;
                badge = "PUSHED";
            } else {
                ny -= step_h * (1.0 - e);
            }
        } else if (op && op->op_type == OP_STACK_POP) {
            if (p < 0.5) {
                double dp = ease_in_out(p / 0.5);
                if (i == 0) {
                    nx = x + 135.0 * dp;
                    fr = 0.91; fg = 0.30; fb = 0.24;
                    tr = 1.0; tg = 1.0; tb = 1.0;
                    badge = "POPPED";
                    br = 0.85; bg = 0.20; bb = 0.18;
                }
            } else {
                double dp = ease_in_out((p - 0.5) / 0.5);
                ny += step_h * (1.0 - dp);
            }
        } else if (op && op->op_type == OP_STACK_PEEK && i == 0) {
            fr = 0.16; fg = 0.71; fb = 0.60;
            tr = 1.0; tg = 1.0; tb = 1.0;
            badge = "PEEK TOP";
            br = 0.16; bg = 0.60; bb = 0.50;
        }

        cairo_set_source_rgb(cr, fr, fg, fb);
        cairo_rectangle(cr, nx, ny, nw, nh);
        cairo_fill(cr);

        cairo_set_source_rgb(cr, 0, 0, 0);
        cairo_rectangle(cr, nx, ny, nw, nh);
        cairo_stroke(cr);

        cairo_set_source_rgb(cr, tr, tg, tb);
        snprintf(buf, sizeof(buf), "%d", draw_s->items[i]);
        cairo_text_extents(cr, buf, &ext);
        cairo_move_to(cr, nx + (nw - ext.width) / 2.0, ny + (nh + ext.height) / 2.0);
        cairo_show_text(cr, buf);

        if (badge) {
            draw_badge_above(cr, nx + nw + 42.0, ny + nh / 2.0 + 7.0, badge, br, bg, bb);
        }

        // Link line down
        cairo_set_source_rgb(cr, 0, 0, 0);
        cairo_move_to(cr, nx + nw / 2.0, ny + nh);
        cairo_line_to(cr, x + nw / 2.0, ny + nh + gap);
        cairo_stroke(cr);

        if (i == draw_s->count - 1) {
            double null_y = ny + step_h;
            cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
            cairo_rectangle(cr, x, null_y, nw, nh);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
            cairo_rectangle(cr, x, null_y, nw, nh);
            cairo_stroke(cr);
            cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
            cairo_text_extents(cr, "NULL", &ext);
            cairo_move_to(cr, x + (nw - ext.width) / 2.0, null_y + (nh + ext.height) / 2.0);
            cairo_show_text(cr, "NULL");
        }
    }

    cairo_restore(cr);
}

// --- 3. Queue Frame Renderer ---
static void render_queue_frame(cairo_t *cr, const SimList *prev_s, const SimList *curr_s, const HistoryOp *op, double p) {
    double e = ease_in_out(p);
    const SimList *draw_q = (op && op->op_type == OP_QUEUE_DEQUEUE && p < 0.5) ? prev_s : curr_s;

    int max_n = draw_q->count + 1;
    double w = 54.0, h = 44.0, sp = 34.0;
    double total_needed = 90.0 + max_n * (w + sp);
    double scale = 1.0;
    if (total_needed > VIDEO_W) {
        scale = (double)(VIDEO_W - 20) / total_needed;
        if (scale < 0.52) scale = 0.52;
    }

    cairo_save(cr);
    if (scale < 1.0) {
        cairo_translate(cr, 10.0, (VIDEO_H / 2.0 + 10.0) * (1.0 - scale));
        cairo_scale(cr, scale, scale);
    }

    double x = 45.0, y = 205.0;
    cairo_text_extents_t ext;
    char buf[32];

    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_set_line_width(cr, 2.0);
    cairo_set_font_size(cr, 13.0);

    // FRONT indicator
    cairo_text_extents(cr, "FRONT", &ext);
    cairo_move_to(cr, x, y - h / 2.0 - 15);
    cairo_show_text(cr, "FRONT");
    cairo_move_to(cr, x + 15, y - h / 2.0 - 10);
    cairo_line_to(cr, x + 15, y - h / 2.0);
    cairo_stroke(cr);

    if (draw_q->count == 0) {
        cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
        cairo_rectangle(cr, x, y - h / 2.0, w, h);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
        cairo_rectangle(cr, x, y - h / 2.0, w, h);
        cairo_stroke(cr);
        cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
        cairo_text_extents(cr, "NULL", &ext);
        cairo_move_to(cr, x + (w - ext.width) / 2.0, y + ext.height / 2.0);
        cairo_show_text(cr, "NULL");
        cairo_restore(cr);
        return;
    }

    double step_w = w + sp;
    for (int i = 0; i < draw_q->count; i++) {
        double nx = x + i * step_w;
        double ny = y;
        double fr = 1.0, fg = 1.0, fb = 1.0;
        double tr = 0.0, tg = 0.0, tb = 0.0;
        const char *badge = NULL;
        double br = 0.15, bg = 0.68, bb = 0.38;

        if (op && op->op_type == OP_QUEUE_ENQUEUE && i == draw_q->count - 1) {
            nx += 65.0 * (1.0 - e);
            fr = 0.18; fg = 0.80; fb = 0.44;
            tr = 1.0; tg = 1.0; tb = 1.0;
            badge = "ENQUEUED";
        } else if (op && op->op_type == OP_QUEUE_DEQUEUE) {
            if (p < 0.5) {
                double dp = ease_in_out(p / 0.5);
                if (i == 0) {
                    ny = y - 62.0 * dp;
                    fr = 0.91; fg = 0.30; fb = 0.24;
                    tr = 1.0; tg = 1.0; tb = 1.0;
                    badge = "DEQUEUED";
                    br = 0.85; bg = 0.20; bb = 0.18;
                }
            } else {
                double dp = ease_in_out((p - 0.5) / 0.5);
                nx += step_w * (1.0 - dp);
            }
        } else if (op && op->op_type == OP_QUEUE_PEEK && i == 0) {
            fr = 0.16; fg = 0.71; fb = 0.60;
            tr = 1.0; tg = 1.0; tb = 1.0;
            badge = "PEEK FRONT";
            br = 0.16; bg = 0.60; bb = 0.50;
        }

        cairo_set_source_rgb(cr, fr, fg, fb);
        cairo_rectangle(cr, nx, ny - h / 2.0, w, h);
        cairo_fill(cr);

        cairo_set_source_rgb(cr, 0, 0, 0);
        cairo_rectangle(cr, nx, ny - h / 2.0, w, h);
        cairo_stroke(cr);

        cairo_set_source_rgb(cr, tr, tg, tb);
        snprintf(buf, sizeof(buf), "%d", draw_q->items[i]);
        cairo_text_extents(cr, buf, &ext);
        cairo_move_to(cr, nx + (w - ext.width) / 2.0, ny + ext.height / 2.0);
        cairo_show_text(cr, buf);

        if (badge) {
            draw_badge_above(cr, nx + w / 2.0, ny - h / 2.0 - 4.0, badge, br, bg, bb);
        }

        if (i == draw_q->count - 1) {
            cairo_set_source_rgb(cr, 0, 0, 0);
            cairo_text_extents(cr, "REAR", &ext);
            cairo_move_to(cr, nx, ny + h / 2.0 + 24);
            cairo_show_text(cr, "REAR");
            cairo_move_to(cr, nx + 15, ny + h / 2.0 + 10);
            cairo_line_to(cr, nx + 15, ny + h / 2.0);
            cairo_stroke(cr);
        }

        // Arrow to next
        cairo_set_source_rgb(cr, 0, 0, 0);
        cairo_move_to(cr, nx + w, ny);
        cairo_line_to(cr, nx + w + sp, y);
        cairo_move_to(cr, nx + w + sp - 8, y - 5);
        cairo_line_to(cr, nx + w + sp, y);
        cairo_line_to(cr, nx + w + sp - 8, y + 5);
        cairo_stroke(cr);

        if (i == draw_q->count - 1) {
            double null_x = nx + step_w;
            cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
            cairo_rectangle(cr, null_x, y - h / 2.0, w, h);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
            cairo_rectangle(cr, null_x, y - h / 2.0, w, h);
            cairo_stroke(cr);
            cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
            cairo_text_extents(cr, "NULL", &ext);
            cairo_move_to(cr, null_x + (w - ext.width) / 2.0, y + ext.height / 2.0);
            cairo_show_text(cr, "NULL");
        }
    }

    cairo_restore(cr);
}

// --- 4. AVL Tree Frame Renderer ---
static void draw_sim_avl_edges(cairo_t *cr, SimAvl *node, double e) {
    if (!node) return;
    double h = 34.0;
    double cx = node->prev_x + (node->x - node->prev_x) * e;
    double cy = node->prev_y + (node->y - node->prev_y) * e;

    cairo_set_source_rgb(cr, 0.15, 0.15, 0.15);
    cairo_set_line_width(cr, 2.0);
    if (node->left) {
        double lx = node->left->prev_x + (node->left->x - node->left->prev_x) * e;
        double ly = node->left->prev_y + (node->left->y - node->left->prev_y) * e;
        cairo_move_to(cr, cx, cy + h / 2.0);
        cairo_line_to(cr, lx, ly - h / 2.0);
        cairo_stroke(cr);
        draw_sim_avl_edges(cr, node->left, e);
    }
    if (node->right) {
        double rx = node->right->prev_x + (node->right->x - node->right->prev_x) * e;
        double ry = node->right->prev_y + (node->right->y - node->right->prev_y) * e;
        cairo_move_to(cr, cx, cy + h / 2.0);
        cairo_line_to(cr, rx, ry - h / 2.0);
        cairo_stroke(cr);
        draw_sim_avl_edges(cr, node->right, e);
    }
}

static void draw_sim_avl_nodes(cairo_t *cr, SimAvl *node, double e, int highlight_val, int highlight_mode) {
    if (!node) return;
    double w = 44.0, h = 34.0;
    double cx = node->prev_x + (node->x - node->prev_x) * e;
    double cy = node->prev_y + (node->y - node->prev_y) * e;

    double fr = 1.0, fg = 1.0, fb = 1.0;
    double tr = 0.0, tg = 0.0, tb = 0.0;
    const char *badge = NULL;
    double br = 0.15, bg = 0.68, bb = 0.38;

    if (node->data == highlight_val) {
        if (highlight_mode == 1) { // Inserted
            fr = 0.18; fg = 0.80; fb = 0.44;
            tr = 1.0; tg = 1.0; tb = 1.0;
            badge = "NEW";
        } else if (highlight_mode == 2) { // Deleting
            fr = 0.91; fg = 0.30; fb = 0.24;
            tr = 1.0; tg = 1.0; tb = 1.0;
            badge = "DELETE";
            br = 0.85; bg = 0.20; bb = 0.18;
        }
    } else if (fabs(node->x - node->prev_x) > 2.0 || fabs(node->y - node->prev_y) > 2.0) {
        // Node moved due to AVL rotation!
        fr = 0.85; fg = 0.93; fb = 1.0;
    }

    cairo_set_source_rgb(cr, fr, fg, fb);
    cairo_rectangle(cr, cx - w / 2.0, cy - h / 2.0, w, h);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_rectangle(cr, cx - w / 2.0, cy - h / 2.0, w, h);
    cairo_stroke(cr);

    char buf[32];
    cairo_text_extents_t ext;
    cairo_set_font_size(cr, 13.0);
    snprintf(buf, sizeof(buf), "%d", node->data);
    cairo_text_extents(cr, buf, &ext);
    cairo_set_source_rgb(cr, tr, tg, tb);
    cairo_move_to(cr, cx - ext.width / 2.0, cy + ext.height / 2.0);
    cairo_show_text(cr, buf);

    if (badge) {
        draw_badge_above(cr, cx, cy - h / 2.0 - 3.0, badge, br, bg, bb);
    }

    draw_sim_avl_nodes(cr, node->left, e, highlight_val, highlight_mode);
    draw_sim_avl_nodes(cr, node->right, e, highlight_val, highlight_mode);
}

static void render_avl_frame(cairo_t *cr, SimAvl *prev_root, SimAvl *curr_root, const HistoryOp *op, double p) {
    SimAvl *active_root = curr_root;
    double e = ease_in_out(p);
    int hl_val = op ? op->val : -999999;
    int hl_mode = 0;

    if (op && op->op_type == OP_AVL_INSERT) {
        hl_mode = 1;
    } else if (op && op->op_type == OP_AVL_DELETE) {
        if (p < 0.45 && prev_root) {
            active_root = prev_root;
            e = 1.0;
            hl_mode = 2;
        } else {
            active_root = curr_root;
            e = ease_in_out((p - 0.45) / 0.55);
            hl_mode = 0;
        }
    } else {
        e = 1.0;
    }

    if (!active_root) {
        cairo_text_extents_t ext;
        cairo_set_source_rgb(cr, 0.5, 0.5, 0.5);
        cairo_set_font_size(cr, 15.0);
        cairo_text_extents(cr, "Tree Empty", &ext);
        cairo_move_to(cr, (VIDEO_W - ext.width) / 2.0, 195.0);
        cairo_show_text(cr, "Tree Empty");
        return;
    }

    draw_sim_avl_edges(cr, active_root, e);
    draw_sim_avl_nodes(cr, active_root, e, hl_val, hl_mode);

    // If an AVL rotation occurred during this step, show a clear badge in top-left of canvas
    if (op && op->found > 0) {
        const char *rot_names[] = {
            "",
            "AVL Rebalance: Right Rotation (LL)",
            "AVL Rebalance: Left Rotation (RR)",
            "AVL Rebalance: Left-Right Rotation (LR)",
            "AVL Rebalance: Right-Left Rotation (RL)"
        };
        if (op->found >= 1 && op->found <= 4) {
            draw_badge_above(cr, 130.0, 92.0, rot_names[op->found], 0.16, 0.50, 0.73);
        }
    }
}

// --- 5. Hash Table Frame Renderer ---
static void render_hash_frame(cairo_t *cr, const SimHash *curr_h, const HistoryOp *op, double p) {
    double e = ease_in_out(p);
    double bw = 46.0, bh = 21.0, vs = 4.0, cx = 120.0, nw = 42.0, nh = 21.0, hs = 22.0;
    char buf[32];
    cairo_text_extents_t ext;
    cairo_set_line_width(cr, 1.5);
    cairo_set_font_size(cr, 11.0);

    int active_bucket = -1;
    if (op && (op->op_type == OP_HASH_INSERT || op->op_type == OP_HASH_SEARCH)) {
        active_bucket = op->aux;
    } else if (!op && curr_h->found_bucket >= 0) {
        active_bucket = curr_h->found_bucket;
    }

    for (int i = 0; i < HASH_SIZE; i++) {
        double x = 40.0;
        double y = 76.0 + i * (bh + vs);

        if (i == active_bucket) cairo_set_source_rgb(cr, 0.5, 0.8, 1.0);
        else cairo_set_source_rgb(cr, 0.82, 0.82, 0.82);

        cairo_rectangle(cr, x, y, bw, bh);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0, 0, 0);
        cairo_rectangle(cr, x, y, bw, bh);
        cairo_stroke(cr);

        snprintf(buf, sizeof(buf), "[%d]", i);
        cairo_text_extents(cr, buf, &ext);
        cairo_move_to(cr, x + (bw - ext.width) / 2.0, y + (bh + ext.height) / 2.0 - 1.0);
        cairo_show_text(cr, buf);

        cairo_move_to(cr, x + bw, y + bh / 2.0);
        cairo_line_to(cr, cx, y + bh / 2.0);
        cairo_stroke(cr);

        int count = curr_h->counts[i];
        double cur_x = cx;
        if (count == 0) {
            cairo_set_source_rgb(cr, 0.72, 0.72, 0.72);
            cairo_rectangle(cr, cur_x, y, nw, nh);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
            cairo_rectangle(cr, cur_x, y, nw, nh);
            cairo_stroke(cr);

            cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
            cairo_text_extents(cr, "NULL", &ext);
            cairo_move_to(cr, cur_x + (nw - ext.width) / 2.0, y + (nh + ext.height) / 2.0 - 1.0);
            cairo_show_text(cr, "NULL");
        } else {
            for (int j = 0; j < count; j++) {
                double nx = cur_x;
                double ny = y;
                double fr = 1.0, fg = 1.0, fb = 1.0;
                double tr = 0.0, tg = 0.0, tb = 0.0;

                if (op && op->op_type == OP_HASH_INSERT && i == op->aux) {
                    if (j == 0) {
                        ny = y - 16.0 * (1.0 - e);
                        fr = 0.18; fg = 0.80; fb = 0.44;
                        tr = 1.0; tg = 1.0; tb = 1.0;
                    } else {
                        nx -= (nw + hs) * (1.0 - e);
                    }
                } else if (op && op->op_type == OP_HASH_SEARCH && i == op->aux) {
                    if (p < 0.6) {
                        int scan_j = (int)((p / 0.6) * count);
                        if (scan_j >= count) scan_j = count - 1;
                        if (j == scan_j) {
                            fr = 0.95; fg = 0.61; fb = 0.07;
                            tr = 1.0; tg = 1.0; tb = 1.0;
                        }
                    } else if (op->found && curr_h->buckets[i][j] == op->val) {
                        fr = 0.2; fg = 0.8; fb = 0.2;
                        tr = 1.0; tg = 1.0; tb = 1.0;
                    }
                } else if (!op && curr_h->found_bucket == i && curr_h->buckets[i][j] == curr_h->found_val) {
                    fr = 0.2; fg = 0.8; fb = 0.2;
                    tr = 1.0; tg = 1.0; tb = 1.0;
                }

                cairo_set_source_rgb(cr, fr, fg, fb);
                cairo_rectangle(cr, nx, ny, nw, nh);
                cairo_fill(cr);
                cairo_set_source_rgb(cr, 0, 0, 0);
                cairo_rectangle(cr, nx, ny, nw, nh);
                cairo_stroke(cr);

                cairo_set_source_rgb(cr, tr, tg, tb);
                snprintf(buf, sizeof(buf), "%d", curr_h->buckets[i][j]);
                cairo_text_extents(cr, buf, &ext);
                cairo_move_to(cr, nx + (nw - ext.width) / 2.0, ny + (nh + ext.height) / 2.0 - 1.0);
                cairo_show_text(cr, buf);

                cairo_set_source_rgb(cr, 0, 0, 0);
                cairo_move_to(cr, nx + nw, y + nh / 2.0);
                cairo_line_to(cr, nx + nw + hs, y + nh / 2.0);
                cairo_stroke(cr);

                cur_x += nw + hs;
                if (j == count - 1) {
                    cairo_set_source_rgb(cr, 0.72, 0.72, 0.72);
                    cairo_rectangle(cr, cur_x, y, nw, nh);
                    cairo_fill(cr);
                    cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
                    cairo_rectangle(cr, cur_x, y, nw, nh);
                    cairo_stroke(cr);

                    cairo_set_source_rgb(cr, 0.2, 0.2, 0.2);
                    cairo_text_extents(cr, "NULL", &ext);
                    cairo_move_to(cr, cur_x + (nw - ext.width) / 2.0, y + (nh + ext.height) / 2.0 - 1.0);
                    cairo_show_text(cr, "NULL");
                }
            }
        }
    }
}

// ============================================================================
// BACKGROUND MP4 GENERATION WORKER (WINDOWS MEDIA FOUNDATION H.264)
// ============================================================================

typedef struct {
    struct HistoryPlaybackCtrl *ctrl;
    guint64 version;
    DataStructureType ds_type;
    const char *ds_name;
    int op_count;
    HistoryOp ops[MAX_HISTORY_OPS];
    char temp_mp4_path[512];
    gboolean success;
    char error_msg[256];
} VideoGenJob;

static gboolean write_cairo_surface_to_sink(
    IMFSinkWriter *pWriter,
    DWORD streamIndex,
    cairo_surface_t *surface,
    LONGLONG *rtStart,
    LONGLONG rtDuration
) {
    cairo_surface_flush(surface);
    unsigned char *src = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);

    DWORD cbWidth = 4 * VIDEO_W;
    DWORD cbBuffer = cbWidth * VIDEO_H;
    IMFMediaBuffer *pBuffer = NULL;
    HRESULT hr = MFCreateMemoryBuffer(cbBuffer, &pBuffer);
    if (FAILED(hr)) return FALSE;

    BYTE *pDst = NULL;
    hr = IMFMediaBuffer_Lock(pBuffer, &pDst, NULL, NULL);
    if (FAILED(hr)) {
        IMFMediaBuffer_Release(pBuffer);
        return FALSE;
    }

    // Copy bottom-up so H.264 Color Converter MFT encodes right-side-up
    for (int y = 0; y < VIDEO_H; y++) {
        memcpy(pDst + (VIDEO_H - 1 - y) * cbWidth, src + y * stride, cbWidth);
    }

    IMFMediaBuffer_Unlock(pBuffer);
    IMFMediaBuffer_SetCurrentLength(pBuffer, cbBuffer);

    IMFSample *pSample = NULL;
    hr = MFCreateSample(&pSample);
    if (FAILED(hr)) {
        IMFMediaBuffer_Release(pBuffer);
        return FALSE;
    }

    IMFSample_AddBuffer(pSample, pBuffer);
    IMFSample_SetSampleTime(pSample, *rtStart);
    IMFSample_SetSampleDuration(pSample, rtDuration);

    hr = IMFSinkWriter_WriteSample(pWriter, streamIndex, pSample);
    IMFSample_Release(pSample);
    IMFMediaBuffer_Release(pBuffer);

    *rtStart += rtDuration;
    return SUCCEEDED(hr);
}

static void apply_sim_op(
    DataStructureType ds_type,
    const HistoryOp *op,
    SimList *sim_list,
    SimAvl **sim_avl,
    SimHash *sim_hash
) {
    if (ds_type == DS_LINKED_LIST) {
        sim_list->highlight_idx = -1;
        if (op->op_type == OP_LL_INS_HEAD) {
            for (int i = sim_list->count; i > 0; i--) sim_list->items[i] = sim_list->items[i - 1];
            sim_list->items[0] = op->val;
            sim_list->count++;
        } else if (op->op_type == OP_LL_INS_TAIL) {
            sim_list->items[sim_list->count++] = op->val;
        } else if (op->op_type == OP_LL_INS_POS) {
            int idx = op->aux - 1;
            if (idx < 0) idx = 0;
            if (idx > sim_list->count) idx = sim_list->count;
            for (int i = sim_list->count; i > idx; i--) sim_list->items[i] = sim_list->items[i - 1];
            sim_list->items[idx] = op->val;
            sim_list->count++;
        } else if (op->op_type == OP_LL_DEL_HEAD && sim_list->count > 0) {
            for (int i = 0; i < sim_list->count - 1; i++) sim_list->items[i] = sim_list->items[i + 1];
            sim_list->count--;
        } else if (op->op_type == OP_LL_DEL_TAIL && sim_list->count > 0) {
            sim_list->count--;
        } else if (op->op_type == OP_LL_DEL_POS && sim_list->count > 0) {
            int idx = op->aux - 1;
            if (idx >= 0 && idx < sim_list->count) {
                for (int i = idx; i < sim_list->count - 1; i++) sim_list->items[i] = sim_list->items[i + 1];
                sim_list->count--;
            }
        } else if (op->op_type == OP_LL_SEARCH) {
            if (op->found && op->aux >= 1 && op->aux <= sim_list->count) {
                sim_list->highlight_idx = op->aux - 1;
            }
        }
    } else if (ds_type == DS_STACK) {
        if (op->op_type == OP_STACK_PUSH) {
            for (int i = sim_list->count; i > 0; i--) sim_list->items[i] = sim_list->items[i - 1];
            sim_list->items[0] = op->val;
            sim_list->count++;
        } else if (op->op_type == OP_STACK_POP && sim_list->count > 0) {
            for (int i = 0; i < sim_list->count - 1; i++) sim_list->items[i] = sim_list->items[i + 1];
            sim_list->count--;
        }
    } else if (ds_type == DS_QUEUE) {
        if (op->op_type == OP_QUEUE_ENQUEUE) {
            sim_list->items[sim_list->count++] = op->val;
        } else if (op->op_type == OP_QUEUE_DEQUEUE && sim_list->count > 0) {
            for (int i = 0; i < sim_list->count - 1; i++) sim_list->items[i] = sim_list->items[i + 1];
            sim_list->count--;
        }
    } else if (ds_type == DS_AVL) {
        int dummy_rot = 0;
        if (op->op_type == OP_AVL_INSERT) {
            *sim_avl = sim_avl_ins(*sim_avl, op->val, &dummy_rot);
        } else if (op->op_type == OP_AVL_DELETE) {
            *sim_avl = sim_avl_del(*sim_avl, op->val, &dummy_rot);
        }
        sim_avl_layout(*sim_avl, VIDEO_W / 2.0, 108.0, VIDEO_W / 4.2, 54.0);
    } else if (ds_type == DS_HASH) {
        if (op->op_type == OP_HASH_INSERT) {
            int b = op->aux;
            if (b >= 0 && b < HASH_SIZE && sim_hash->counts[b] < 60) {
                for (int i = sim_hash->counts[b]; i > 0; i--) {
                    sim_hash->buckets[b][i] = sim_hash->buckets[b][i - 1];
                }
                sim_hash->buckets[b][0] = op->val;
                sim_hash->counts[b]++;
            }
            sim_hash->found_bucket = -1;
            sim_hash->found_val = -1;
        } else if (op->op_type == OP_HASH_SEARCH) {
            if (op->found) {
                sim_hash->found_bucket = op->aux;
                sim_hash->found_val = op->val;
            } else {
                sim_hash->found_bucket = -1;
                sim_hash->found_val = -1;
            }
        }
    }
}

static gboolean on_video_gen_finished_main(gpointer user_data);

static gpointer video_gen_thread_func(gpointer user_data) {
    VideoGenJob *job = (VideoGenJob*)user_data;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    ensure_mf_initialized();

    wchar_t wTempPath[512];
    MultiByteToWideChar(CP_UTF8, 0, job->temp_mp4_path, -1, wTempPath, 512);
    DeleteFileW(wTempPath);

    IMFSinkWriter *pWriter = NULL;
    IMFMediaType *pMediaTypeOut = NULL;
    IMFMediaType *pMediaTypeIn = NULL;
    DWORD streamIndex = 0;

    HRESULT hr = MFCreateSinkWriterFromURL(wTempPath, NULL, NULL, &pWriter);
    if (FAILED(hr)) {
        snprintf(job->error_msg, sizeof(job->error_msg), "Failed to create MP4 writer (0x%lx)", (unsigned long)hr);
        job->success = FALSE;
        g_idle_add(on_video_gen_finished_main, job);
        return NULL;
    }

    MFCreateMediaType(&pMediaTypeOut);
    IMFMediaType_SetGUID(pMediaTypeOut, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(pMediaTypeOut, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
    IMFMediaType_SetUINT32(pMediaTypeOut, &MF_MT_AVG_BITRATE, 1400000);
    IMFMediaType_SetUINT32(pMediaTypeOut, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT32(pMediaTypeOut, &MF_MT_MAX_KEYFRAME_SPACING, 10);
    IMFMediaType_SetUINT64(pMediaTypeOut, &MF_MT_FRAME_SIZE, pack_u32_pair(VIDEO_W, VIDEO_H));
    IMFMediaType_SetUINT64(pMediaTypeOut, &MF_MT_FRAME_RATE, pack_u32_pair(VIDEO_FPS, 1));
    IMFMediaType_SetUINT64(pMediaTypeOut, &MF_MT_PIXEL_ASPECT_RATIO, pack_u32_pair(1, 1));

    hr = IMFSinkWriter_AddStream(pWriter, pMediaTypeOut, &streamIndex);
    if (FAILED(hr)) {
        IMFMediaType_Release(pMediaTypeOut);
        IMFSinkWriter_Release(pWriter);
        snprintf(job->error_msg, sizeof(job->error_msg), "Failed to add H.264 stream (0x%lx)", (unsigned long)hr);
        job->success = FALSE;
        g_idle_add(on_video_gen_finished_main, job);
        return NULL;
    }

    MFCreateMediaType(&pMediaTypeIn);
    IMFMediaType_SetGUID(pMediaTypeIn, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(pMediaTypeIn, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    IMFMediaType_SetUINT32(pMediaTypeIn, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT64(pMediaTypeIn, &MF_MT_FRAME_SIZE, pack_u32_pair(VIDEO_W, VIDEO_H));
    IMFMediaType_SetUINT64(pMediaTypeIn, &MF_MT_FRAME_RATE, pack_u32_pair(VIDEO_FPS, 1));
    IMFMediaType_SetUINT64(pMediaTypeIn, &MF_MT_PIXEL_ASPECT_RATIO, pack_u32_pair(1, 1));

    hr = IMFSinkWriter_SetInputMediaType(pWriter, streamIndex, pMediaTypeIn, NULL);
    IMFMediaType_Release(pMediaTypeOut);
    IMFMediaType_Release(pMediaTypeIn);

    if (FAILED(hr) || FAILED(IMFSinkWriter_BeginWriting(pWriter))) {
        IMFSinkWriter_Release(pWriter);
        snprintf(job->error_msg, sizeof(job->error_msg), "Failed to begin MP4 encoding");
        job->success = FALSE;
        g_idle_add(on_video_gen_finished_main, job);
        return NULL;
    }

    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, VIDEO_W, VIDEO_H);
    cairo_t *cr = cairo_create(surface);

    LONGLONG rtStart = 0;
    LONGLONG rtDuration = 10000000 / VIDEO_FPS;

    int intro_frames = 18;
    int frames_per_op = 28;
    if (job->op_count > 6 && job->op_count <= 14) frames_per_op = 22;
    else if (job->op_count > 14) {
        frames_per_op = 280 / job->op_count;
        if (frames_per_op < 12) frames_per_op = 12;
    }
    int outro_frames = 24;
    int total_frames = intro_frames + job->op_count * frames_per_op + outro_frames;
    int frame_counter = 0;

    SimList prev_list, curr_list;
    memset(&prev_list, 0, sizeof(prev_list));
    memset(&curr_list, 0, sizeof(curr_list));
    prev_list.highlight_idx = -1;
    curr_list.highlight_idx = -1;

    SimAvl *prev_avl = NULL;
    SimAvl *curr_avl = NULL;

    SimHash curr_hash;
    memset(&curr_hash, 0, sizeof(curr_hash));
    curr_hash.found_bucket = -1;
    curr_hash.found_val = -1;

    gboolean aborted = FALSE;

    // 1. Render Initial Empty State Frames
    for (int f = 0; f < intro_frames; f++) {
        double ov = (double)(frame_counter++) / (double)total_frames;
        draw_video_hud(cr, job->ds_name, 0, job->op_count, NULL, ov, 0);
        if (job->ds_type == DS_LINKED_LIST) render_ll_frame(cr, &curr_list, &curr_list, NULL, 1.0);
        else if (job->ds_type == DS_STACK) render_stack_frame(cr, &curr_list, &curr_list, NULL, 1.0);
        else if (job->ds_type == DS_QUEUE) render_queue_frame(cr, &curr_list, &curr_list, NULL, 1.0);
        else if (job->ds_type == DS_AVL) render_avl_frame(cr, NULL, NULL, NULL, 1.0);
        else if (job->ds_type == DS_HASH) render_hash_frame(cr, &curr_hash, NULL, 1.0);

        if (!write_cairo_surface_to_sink(pWriter, streamIndex, surface, &rtStart, rtDuration)) {
            aborted = TRUE;
            break;
        }
    }

    // 2. Render Each Operation Chronologically
    for (int i = 0; i < job->op_count && !aborted; i++) {
        // Check if superseded by a newer operation
        g_mutex_lock(&job->ctrl->lock);
        guint64 latest_ver = job->ctrl->current_version;
        g_mutex_unlock(&job->ctrl->lock);
        if (latest_ver != job->version) {
            aborted = TRUE;
            snprintf(job->error_msg, sizeof(job->error_msg), "Superseded by newer operation");
            break;
        }

        prev_list = curr_list;
        if (prev_avl) sim_avl_free(prev_avl);
        prev_avl = sim_avl_clone(curr_avl);

        HistoryOp *op = &job->ops[i];
        apply_sim_op(job->ds_type, op, &curr_list, &curr_avl, &curr_hash);
        if (job->ds_type == DS_AVL && curr_avl) {
            sim_avl_sync_prev(curr_avl, prev_avl);
        }

        for (int f = 0; f < frames_per_op; f++) {
            double p = (double)f / (double)(frames_per_op - 1);
            double ov = (double)(frame_counter++) / (double)total_frames;
            draw_video_hud(cr, job->ds_name, i + 1, job->op_count, op, ov, 1);

            if (job->ds_type == DS_LINKED_LIST) render_ll_frame(cr, &prev_list, &curr_list, op, p);
            else if (job->ds_type == DS_STACK) render_stack_frame(cr, &prev_list, &curr_list, op, p);
            else if (job->ds_type == DS_QUEUE) render_queue_frame(cr, &prev_list, &curr_list, op, p);
            else if (job->ds_type == DS_AVL) render_avl_frame(cr, prev_avl, curr_avl, op, p);
            else if (job->ds_type == DS_HASH) render_hash_frame(cr, &curr_hash, op, p);

            if (!write_cairo_surface_to_sink(pWriter, streamIndex, surface, &rtStart, rtDuration)) {
                aborted = TRUE;
                break;
            }
        }
    }

    // 3. Render Final State Hold Frames (matching exact current state)
    if (!aborted) {
        if (prev_avl) { sim_avl_free(prev_avl); prev_avl = NULL; }
        prev_avl = sim_avl_clone(curr_avl);
        if (curr_avl) sim_avl_sync_prev(curr_avl, prev_avl);

        for (int f = 0; f < outro_frames; f++) {
            double ov = (f == outro_frames - 1) ? 1.0 : (double)(frame_counter++) / (double)total_frames;
            draw_video_hud(cr, job->ds_name, job->op_count, job->op_count, NULL, ov, 2);

            if (job->ds_type == DS_LINKED_LIST) render_ll_frame(cr, &curr_list, &curr_list, NULL, 1.0);
            else if (job->ds_type == DS_STACK) render_stack_frame(cr, &curr_list, &curr_list, NULL, 1.0);
            else if (job->ds_type == DS_QUEUE) render_queue_frame(cr, &curr_list, &curr_list, NULL, 1.0);
            else if (job->ds_type == DS_AVL) render_avl_frame(cr, curr_avl, curr_avl, NULL, 1.0);
            else if (job->ds_type == DS_HASH) render_hash_frame(cr, &curr_hash, NULL, 1.0);

            if (!write_cairo_surface_to_sink(pWriter, streamIndex, surface, &rtStart, rtDuration)) {
                aborted = TRUE;
                break;
            }
        }
    }

    if (prev_avl) sim_avl_free(prev_avl);
    if (curr_avl) sim_avl_free(curr_avl);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);

    if (!aborted) {
        hr = IMFSinkWriter_Finalize(pWriter);
        job->success = SUCCEEDED(hr);
        if (!job->success) {
            snprintf(job->error_msg, sizeof(job->error_msg), "Failed to finalize MP4 (0x%lx)", (unsigned long)hr);
        }
    } else {
        job->success = FALSE;
    }

    IMFSinkWriter_Release(pWriter);
    if (!job->success) {
        DeleteFileW(wTempPath);
    }

    g_idle_add(on_video_gen_finished_main, job);
    return NULL;
}

// ============================================================================
// MP4 PLAYER & READER MANAGEMENT (MAIN THREAD)
// ============================================================================

static void close_player_reader(struct HistoryPlaybackCtrl *ctrl) {
    if (ctrl->playback_timer_id) {
        g_source_remove(ctrl->playback_timer_id);
        ctrl->playback_timer_id = 0;
    }
    ctrl->is_playing = FALSE;
    if (ctrl->play_pause_btn) {
        gtk_button_set_label(GTK_BUTTON(ctrl->play_pause_btn), "▶ Play");
    }
    if (ctrl->reader) {
        IMFSourceReader_Release(ctrl->reader);
        ctrl->reader = NULL;
    }
}

static void update_time_and_progress_ui(struct HistoryPlaybackCtrl *ctrl) {
    double cur_sec = (double)ctrl->current_pos_100ns / 10000000.0;
    double tot_sec = (double)ctrl->duration_100ns / 10000000.0;
    if (cur_sec < 0.0) cur_sec = 0.0;
    if (tot_sec < 0.0) tot_sec = 0.0;
    if (cur_sec > tot_sec && tot_sec > 0.0) cur_sec = tot_sec;

    int cur_m = (int)(cur_sec / 60.0);
    double cur_s = cur_sec - cur_m * 60.0;
    int tot_m = (int)(tot_sec / 60.0);
    double tot_s = tot_sec - tot_m * 60.0;

    char buf[64];
    snprintf(buf, sizeof(buf), "%02d:%04.1f / %02d:%04.1f", cur_m, cur_s, tot_m, tot_s);
    if (ctrl->time_label) {
        gtk_label_set_text(GTK_LABEL(ctrl->time_label), buf);
    }

    if (ctrl->progress_scale && tot_sec > 0.001) {
        ctrl->suppress_seek_signal = TRUE;
        gtk_range_set_value(GTK_RANGE(ctrl->progress_scale), (cur_sec / tot_sec) * 100.0);
        ctrl->suppress_seek_signal = FALSE;
    }
}

static gboolean read_next_mp4_frame(struct HistoryPlaybackCtrl *ctrl, gboolean *eof_out) {
    if (eof_out) *eof_out = FALSE;
    if (!ctrl->reader) return FALSE;

    DWORD flags = 0;
    LONGLONG ts = 0;
    IMFSample *pSample = NULL;
    HRESULT hr = IMFSourceReader_ReadSample(
        ctrl->reader,
        MF_SOURCE_READER_FIRST_VIDEO_STREAM,
        0,
        NULL,
        &flags,
        &ts,
        &pSample
    );

    if (FAILED(hr)) {
        if (pSample) IMFSample_Release(pSample);
        return FALSE;
    }

    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
        if (pSample) IMFSample_Release(pSample);
        if (eof_out) *eof_out = TRUE;
        return FALSE;
    }

    if (pSample) {
        IMFMediaBuffer *pBuf = NULL;
        hr = IMFSample_ConvertToContiguousBuffer(pSample, &pBuf);
        if (SUCCEEDED(hr) && pBuf) {
            BYTE *pData = NULL;
            DWORD len = 0;
            if (SUCCEEDED(IMFMediaBuffer_Lock(pBuf, &pData, NULL, &len))) {
                DWORD expected = VIDEO_W * VIDEO_H * 4;
                DWORD copy_len = (len < expected) ? len : expected;
                memcpy(ctrl->frame_bgra, pData, copy_len);
                IMFMediaBuffer_Unlock(pBuf);
            }
            IMFMediaBuffer_Release(pBuf);
        }
        IMFSample_Release(pSample);
        ctrl->current_pos_100ns = ts;
        if (ctrl->current_pos_100ns > ctrl->duration_100ns) {
            ctrl->duration_100ns = ctrl->current_pos_100ns;
        }
        update_time_and_progress_ui(ctrl);
        if (ctrl->video_area) gtk_widget_queue_draw(ctrl->video_area);
        return TRUE;
    }
    return TRUE;
}

static gboolean seek_mp4_reader(struct HistoryPlaybackCtrl *ctrl, gint64 target_100ns) {
    if (!ctrl->reader) return FALSE;
    if (target_100ns < 0) target_100ns = 0;
    if (ctrl->duration_100ns > 0 && target_100ns > ctrl->duration_100ns) {
        target_100ns = ctrl->duration_100ns;
    }

    PROPVARIANT var;
    PropVariantInit(&var);
    var.vt = VT_I8;
    var.hVal.QuadPart = target_100ns;
    HRESULT hr = IMFSourceReader_SetCurrentPosition(ctrl->reader, &GUID_NULL, &var);
    PropVariantClear(&var);
    if (FAILED(hr)) return FALSE;

    // Decode frames up to target_100ns so keyframe seek lands on exact requested frame
    for (int i = 0; i < 15; i++) {
        gboolean eof = FALSE;
        if (!read_next_mp4_frame(ctrl, &eof) || eof) break;
        if (ctrl->current_pos_100ns >= target_100ns - (10000000 / VIDEO_FPS / 2)) break;
    }
    return TRUE;
}

static gboolean open_mp4_in_player(struct HistoryPlaybackCtrl *ctrl) {
    ensure_mf_initialized();
    close_player_reader(ctrl);

    wchar_t wReaderPath[512];
    MultiByteToWideChar(CP_UTF8, 0, ctrl->reader_mp4_path, -1, wReaderPath, 512);

    IMFAttributes *pAttr = NULL;
    MFCreateAttributes(&pAttr, 1);
    IMFAttributes_SetUINT32(pAttr, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    HRESULT hr = MFCreateSourceReaderFromURL(wReaderPath, pAttr, &ctrl->reader);
    IMFAttributes_Release(pAttr);
    if (FAILED(hr) || !ctrl->reader) {
        ctrl->has_valid_video = FALSE;
        return FALSE;
    }

    IMFMediaType *pReadType = NULL;
    MFCreateMediaType(&pReadType);
    IMFMediaType_SetGUID(pReadType, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(pReadType, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    hr = IMFSourceReader_SetCurrentMediaType(ctrl->reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, pReadType);
    IMFMediaType_Release(pReadType);

    if (FAILED(hr)) {
        IMFSourceReader_Release(ctrl->reader);
        ctrl->reader = NULL;
        ctrl->has_valid_video = FALSE;
        return FALSE;
    }

    PROPVARIANT var;
    PropVariantInit(&var);
    ctrl->duration_100ns = 0;
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(ctrl->reader, MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &var))) {
        ctrl->duration_100ns = (gint64)var.uhVal.QuadPart;
        PropVariantClear(&var);
    }

    ctrl->current_pos_100ns = 0;
    ctrl->has_valid_video = TRUE;

    // Decode and display the initial frame
    gboolean eof = FALSE;
    read_next_mp4_frame(ctrl, &eof);
    return TRUE;
}

static gboolean on_playback_tick(gpointer user_data) {
    struct HistoryPlaybackCtrl *ctrl = (struct HistoryPlaybackCtrl*)user_data;
    if (!ctrl->is_playing || !ctrl->reader) {
        ctrl->playback_timer_id = 0;
        return FALSE;
    }

    gboolean eof = FALSE;
    if (!read_next_mp4_frame(ctrl, &eof) || eof) {
        ctrl->is_playing = FALSE;
        ctrl->playback_timer_id = 0;
        ctrl->current_pos_100ns = ctrl->duration_100ns;
        update_time_and_progress_ui(ctrl);
        if (ctrl->play_pause_btn) {
            gtk_button_set_label(GTK_BUTTON(ctrl->play_pause_btn), "▶ Play");
        }
        if (ctrl->video_status_label) {
            gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
                "<span foreground='#27ae60' size='small'>Playback finished (Current State shown). Click Replay to watch again.</span>");
        }
        return FALSE;
    }
    return TRUE;
}

static void start_background_video_gen(struct HistoryPlaybackCtrl *ctrl);

static gboolean on_video_gen_finished_main(gpointer user_data) {
    VideoGenJob *job = (VideoGenJob*)user_data;
    struct HistoryPlaybackCtrl *ctrl = job->ctrl;

    wchar_t wTemp[512], wActive[512], wReader[512];
    MultiByteToWideChar(CP_UTF8, 0, job->temp_mp4_path, -1, wTemp, 512);
    MultiByteToWideChar(CP_UTF8, 0, ctrl->active_mp4_path, -1, wActive, 512);
    MultiByteToWideChar(CP_UTF8, 0, ctrl->reader_mp4_path, -1, wReader, 512);

    g_mutex_lock(&ctrl->lock);
    guint64 latest_ver = ctrl->current_version;
    g_mutex_unlock(&ctrl->lock);

    if (job->version != latest_ver || ctrl->pending_regen) {
        DeleteFileW(wTemp);
        ctrl->is_generating = FALSE;
        ctrl->pending_regen = FALSE;
        g_free(job);
        start_background_video_gen(ctrl);
        return FALSE;
    }

    ctrl->is_generating = FALSE;
    if (ctrl->regen_btn) gtk_widget_set_sensitive(ctrl->regen_btn, TRUE);

    if (job->success) {
        close_player_reader(ctrl);
        CopyFileW(wTemp, wActive, FALSE);
        MoveFileExW(wTemp, wReader, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);

        if (open_mp4_in_player(ctrl)) {
            ctrl->generated_version = job->version;
            // Seek to end frame initially or start at 0 ready to play?
            // Starting at frame 0 ready to play (or auto-playing) lets the user immediately press Play or Replay!
            if (ctrl->video_status_label) {
                char msg[700];
                snprintf(msg, sizeof(msg),
                    "<span foreground='#27ae60' size='small'>MP4 Ready (%d op%s) — Saved: %s</span>",
                    job->op_count, job->op_count == 1 ? "" : "s", ctrl->active_mp4_path);
                gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label), msg);
            }
        } else {
            if (ctrl->video_status_label) {
                gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
                    "<span foreground='#c0392b' size='small'>Error: Generated MP4 file could not be loaded.</span>");
            }
        }
    } else {
        DeleteFileW(wTemp);
        if (ctrl->video_status_label) {
            char msg[512];
            snprintf(msg, sizeof(msg),
                "<span foreground='#c0392b' size='small'>Video generation error: %s</span>", job->error_msg);
            gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label), msg);
        }
    }

    if (ctrl->video_area) gtk_widget_queue_draw(ctrl->video_area);
    g_free(job);
    return FALSE;
}

static void start_background_video_gen(struct HistoryPlaybackCtrl *ctrl) {
    g_mutex_lock(&ctrl->lock);
    int count = ctrl->op_count;
    guint64 ver = ctrl->current_version;
    g_mutex_unlock(&ctrl->lock);

    if (count == 0) {
        if (ctrl->video_status_label) {
            gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
                "<span foreground='#7f8c8d' size='small'>No operations performed yet. Perform an operation first.</span>");
        }
        return;
    }

    if (ctrl->is_generating) {
        ctrl->pending_regen = TRUE;
        if (ctrl->video_status_label) {
            gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
                "<span foreground='#e67e22' size='small'>New operation queued — regenerating updated MP4...</span>");
        }
        return;
    }

    // Pause active playback if user modifies structure or regenerates
    if (ctrl->is_playing) {
        ctrl->is_playing = FALSE;
        if (ctrl->playback_timer_id) {
            g_source_remove(ctrl->playback_timer_id);
            ctrl->playback_timer_id = 0;
        }
        if (ctrl->play_pause_btn) {
            gtk_button_set_label(GTK_BUTTON(ctrl->play_pause_btn), "▶ Play");
        }
    }

    ctrl->is_generating = TRUE;
    ctrl->pending_regen = FALSE;

    VideoGenJob *job = g_malloc0(sizeof(VideoGenJob));
    job->ctrl = ctrl;
    job->version = ver;
    job->ds_type = ctrl->ds_type;
    job->ds_name = ctrl->ds_name;

    g_mutex_lock(&ctrl->lock);
    job->op_count = ctrl->op_count;
    memcpy(job->ops, ctrl->ops, sizeof(HistoryOp) * job->op_count);
    g_mutex_unlock(&ctrl->lock);

    snprintf(job->temp_mp4_path, sizeof(job->temp_mp4_path),
             "history_%s_temp_%llu.mp4", ctrl->file_prefix, (unsigned long long)ver);

    if (ctrl->video_status_label) {
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#2980b9' size='small'>Generating MP4 video in background...</span>");
    }

    GThread *th = g_thread_new("mp4-gen-worker", video_gen_thread_func, job);
    g_thread_unref(th);
}

// ============================================================================
// UI CALLBACKS FOR HISTORICAL PLAYBACK CONTROLS
// ============================================================================

static gboolean on_draw_video_viewport(GtkWidget *widget, cairo_t *cr, gpointer user_data) {
    struct HistoryPlaybackCtrl *ctrl = (struct HistoryPlaybackCtrl*)user_data;
    int w = gtk_widget_get_allocated_width(widget);
    int h = gtk_widget_get_allocated_height(widget);

    // Dark theater background
    cairo_set_source_rgb(cr, 0.11, 0.15, 0.19);
    cairo_paint(cr);

    if (ctrl->has_valid_video && ctrl->frame_bgra) {
        cairo_surface_t *img = cairo_image_surface_create_for_data(
            ctrl->frame_bgra,
            CAIRO_FORMAT_RGB24,
            VIDEO_W,
            VIDEO_H,
            VIDEO_W * 4
        );

        double sx = (double)w / (double)VIDEO_W;
        double sy = (double)h / (double)VIDEO_H;
        double scale = (sx < sy) ? sx : sy;
        double ox = (w - VIDEO_W * scale) / 2.0;
        double oy = (h - VIDEO_H * scale) / 2.0;

        cairo_save(cr);
        cairo_translate(cr, ox, oy);
        cairo_scale(cr, scale, scale);
        cairo_set_source_surface(cr, img, 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);

        cairo_surface_destroy(img);
    } else {
        // Placeholder state when no operations have been recorded yet
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_text_extents_t ext;

        cairo_set_source_rgb(cr, 0.204, 0.596, 0.859);
        cairo_arc(cr, w / 2.0, h / 2.0 - 18, 22, 0, 2 * M_PI);
        cairo_fill(cr);

        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_move_to(cr, w / 2.0 - 6, h / 2.0 - 28);
        cairo_line_to(cr, w / 2.0 + 10, h / 2.0 - 18);
        cairo_line_to(cr, w / 2.0 - 6, h / 2.0 - 8);
        cairo_close_path(cr);
        cairo_fill(cr);

        const char *line1 = ctrl->is_generating
            ? "Generating Historical MP4 Video..."
            : "No Operations Recorded Yet";
        cairo_set_font_size(cr, 13.0);
        cairo_set_source_rgb(cr, 0.92, 0.94, 0.95);
        cairo_text_extents(cr, line1, &ext);
        cairo_move_to(cr, (w - ext.width) / 2.0, h / 2.0 + 20);
        cairo_show_text(cr, line1);

        const char *line2 = "Perform operations on the data structure to record & replay MP4";
        cairo_set_font_size(cr, 10.5);
        cairo_set_source_rgb(cr, 0.65, 0.71, 0.75);
        cairo_text_extents(cr, line2, &ext);
        cairo_move_to(cr, (w - ext.width) / 2.0, h / 2.0 + 38);
        cairo_show_text(cr, line2);
    }

    return FALSE;
}

static void on_play_pause_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    struct HistoryPlaybackCtrl *ctrl = (struct HistoryPlaybackCtrl*)user_data;

    if (ctrl->op_count == 0) {
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#c0392b' size='small'>Operation history is empty. Perform operations before playing.</span>");
        return;
    }

    if (ctrl->is_generating) {
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#e67e22' size='small'>Please wait — MP4 video is currently generating...</span>");
        return;
    }

    if (!ctrl->has_valid_video || !ctrl->reader) {
        if (!open_mp4_in_player(ctrl)) {
            gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
                "<span foreground='#c0392b' size='small'>MP4 file cannot be loaded. Click 'Regenerate' to rebuild.</span>");
            return;
        }
    }

    if (ctrl->is_playing) {
        ctrl->is_playing = FALSE;
        if (ctrl->playback_timer_id) {
            g_source_remove(ctrl->playback_timer_id);
            ctrl->playback_timer_id = 0;
        }
        gtk_button_set_label(GTK_BUTTON(ctrl->play_pause_btn), "▶ Play");
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#7f8c8d' size='small'>Playback paused.</span>");
    } else {
        // If at the end of the video, restart from 0
        if (ctrl->duration_100ns > 0 && ctrl->current_pos_100ns >= ctrl->duration_100ns - 500000) {
            seek_mp4_reader(ctrl, 0);
        }
        ctrl->is_playing = TRUE;
        gtk_button_set_label(GTK_BUTTON(ctrl->play_pause_btn), "⏸ Pause");
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#2980b9' size='small'>Playing historical operations MP4...</span>");
        if (ctrl->playback_timer_id) g_source_remove(ctrl->playback_timer_id);
        ctrl->playback_timer_id = g_timeout_add(1000 / VIDEO_FPS, on_playback_tick, ctrl);
    }
}

static void on_replay_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    struct HistoryPlaybackCtrl *ctrl = (struct HistoryPlaybackCtrl*)user_data;

    if (ctrl->op_count == 0) {
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#c0392b' size='small'>No operations to replay. Perform operations first!</span>");
        return;
    }

    if (ctrl->is_generating) {
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#e67e22' size='small'>MP4 generation in progress — replay will be ready shortly.</span>");
        return;
    }

    if (!ctrl->has_valid_video || !ctrl->reader) {
        if (!open_mp4_in_player(ctrl)) {
            start_background_video_gen(ctrl);
            return;
        }
    }

    if (ctrl->playback_timer_id) {
        g_source_remove(ctrl->playback_timer_id);
        ctrl->playback_timer_id = 0;
    }

    seek_mp4_reader(ctrl, 0);
    ctrl->is_playing = TRUE;
    gtk_button_set_label(GTK_BUTTON(ctrl->play_pause_btn), "⏸ Pause");
    gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
        "<span foreground='#2980b9' size='small'>Replaying all operations from initial empty state...</span>");
    ctrl->playback_timer_id = g_timeout_add(1000 / VIDEO_FPS, on_playback_tick, ctrl);
}

static void on_regen_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    struct HistoryPlaybackCtrl *ctrl = (struct HistoryPlaybackCtrl*)user_data;
    if (ctrl->op_count == 0) {
        gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
            "<span foreground='#c0392b' size='small'>Operation history is empty — perform operations first.</span>");
        return;
    }
    g_mutex_lock(&ctrl->lock);
    ctrl->current_version++;
    g_mutex_unlock(&ctrl->lock);
    start_background_video_gen(ctrl);
}

static void on_progress_value_changed(GtkRange *range, gpointer user_data) {
    struct HistoryPlaybackCtrl *ctrl = (struct HistoryPlaybackCtrl*)user_data;
    if (ctrl->suppress_seek_signal) return;
    if (!ctrl->has_valid_video || !ctrl->reader || ctrl->duration_100ns <= 0) return;

    double pct = gtk_range_get_value(range) / 100.0;
    gint64 target = (gint64)(pct * (double)ctrl->duration_100ns);
    seek_mp4_reader(ctrl, target);
}

// ============================================================================
// PUBLIC API: RECORD OPERATION & CREATE PLAYBACK UI PANEL
// ============================================================================

void record_operation(struct CommonControls *c, OpType op_type, int val, int aux, int found, const char *desc) {
    if (!c || !c->playback) return;
    struct HistoryPlaybackCtrl *ctrl = c->playback;

    g_mutex_lock(&ctrl->lock);
    if (ctrl->op_count >= MAX_HISTORY_OPS) {
        // Shift history to keep most recent operations if buffer is full
        memmove(&ctrl->ops[0], &ctrl->ops[1], sizeof(HistoryOp) * (MAX_HISTORY_OPS - 1));
        ctrl->op_count = MAX_HISTORY_OPS - 1;
    }

    HistoryOp *op = &ctrl->ops[ctrl->op_count];
    ctrl->op_count++;
    op->seq_num = ctrl->op_count;

    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    if (tm_info) {
        strftime(op->timestamp, sizeof(op->timestamp), "%H:%M:%S", tm_info);
    } else {
        strncpy(op->timestamp, "00:00:00", sizeof(op->timestamp));
    }

    op->op_type = op_type;
    op->val = val;
    op->aux = aux;
    op->found = found;
    strncpy(op->desc, desc ? desc : "Operation", sizeof(op->desc) - 1);
    op->desc[sizeof(op->desc) - 1] = '\0';

    ctrl->current_version++;
    int total_ops = ctrl->op_count;
    HistoryOp op_copy = *op;
    g_mutex_unlock(&ctrl->lock);

    // Update operation badge count
    if (ctrl->op_count_label) {
        char count_buf[64];
        snprintf(count_buf, sizeof(count_buf), "%d Op%s Recorded", total_ops, total_ops == 1 ? "" : "s");
        gtk_label_set_text(GTK_LABEL(ctrl->op_count_label), count_buf);
    }

    // Add entry to chronological operation log in UI
    if (ctrl->history_list_box) {
        char row_text[256];
        snprintf(row_text, sizeof(row_text), "#%d  [%s]  %s", op_copy.seq_num, op_copy.timestamp, op_copy.desc);
        GtkWidget *lbl = gtk_label_new(row_text);
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        gtk_widget_set_margin_start(lbl, 6);
        gtk_widget_set_margin_end(lbl, 6);
        gtk_widget_set_margin_top(lbl, 2);
        gtk_widget_set_margin_bottom(lbl, 2);
        gtk_box_pack_start(GTK_BOX(ctrl->history_list_box), lbl, FALSE, FALSE, 0);
        gtk_widget_show(lbl);
    }

    // Automatically generate/update the MP4 video in the background
    start_background_video_gen(ctrl);
}

GtkWidget* create_playback_panel(struct CommonControls *c, DataStructureType ds_type) {
    ensure_mf_initialized();

    struct HistoryPlaybackCtrl *ctrl = g_malloc0(sizeof(struct HistoryPlaybackCtrl));
    g_mutex_init(&ctrl->lock);
    ctrl->ds_type = ds_type;
    ctrl->frame_bgra = g_malloc0(VIDEO_W * VIDEO_H * 4);

    switch (ds_type) {
        case DS_LINKED_LIST: ctrl->ds_name = "LINKED LIST"; ctrl->file_prefix = "linked_list"; break;
        case DS_STACK:       ctrl->ds_name = "STACK";       ctrl->file_prefix = "stack";       break;
        case DS_QUEUE:       ctrl->ds_name = "QUEUE";       ctrl->file_prefix = "queue";       break;
        case DS_AVL:         ctrl->ds_name = "AVL TREE";    ctrl->file_prefix = "avl_tree";    break;
        case DS_HASH:        ctrl->ds_name = "HASH TABLE";  ctrl->file_prefix = "hash_table";  break;
        default:             ctrl->ds_name = "STRUCTURE";   ctrl->file_prefix = "structure";   break;
    }

    snprintf(ctrl->active_mp4_path, sizeof(ctrl->active_mp4_path), "history_%s.mp4", ctrl->file_prefix);
    snprintf(ctrl->reader_mp4_path, sizeof(ctrl->reader_mp4_path), "history_%s_play.mp4", ctrl->file_prefix);

    if (g_ctrl_count < 10) {
        g_all_ctrls[g_ctrl_count++] = ctrl;
    }
    c->ds_type = ds_type;
    c->playback = ctrl;

    // Outer container card for Historical Playback
    GtkWidget *panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(panel), "playback-panel");
    gtk_widget_set_size_request(panel, 390, -1);
    gtk_widget_set_hexpand(panel, FALSE);
    gtk_widget_set_vexpand(panel, TRUE);

    // Header Row: Title + Recorded Ops Count
    GtkWidget *hdr_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *title_lbl = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title_lbl),
        "<span font='13' weight='bold' foreground='#2c3e50'>🎬 Historical Playback</span>");
    gtk_widget_set_halign(title_lbl, GTK_ALIGN_START);

    ctrl->op_count_label = gtk_label_new("0 Ops Recorded");
    gtk_widget_set_halign(ctrl->op_count_label, GTK_ALIGN_END);
    gtk_widget_set_hexpand(ctrl->op_count_label, TRUE);

    gtk_box_pack_start(GTK_BOX(hdr_box), title_lbl, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(hdr_box), ctrl->op_count_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(panel), hdr_box, FALSE, FALSE, 0);

    // Subtitle
    GtkWidget *sub_lbl = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(sub_lbl),
        "<span size='small' foreground='#7f8c8d'>View Previous Operations (MP4 Replay from Initial to Current State)</span>");
    gtk_widget_set_halign(sub_lbl, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(panel), sub_lbl, FALSE, FALSE, 0);

    // Compact MP4 Video Viewport (16:9 ratio: 368 x 212)
    ctrl->video_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(ctrl->video_area, 368, 212);
    gtk_widget_set_hexpand(ctrl->video_area, TRUE);
    gtk_widget_set_vexpand(ctrl->video_area, FALSE);
    g_signal_connect(ctrl->video_area, "draw", G_CALLBACK(on_draw_video_viewport), ctrl);
    gtk_box_pack_start(GTK_BOX(panel), ctrl->video_area, FALSE, FALSE, 2);

    // Progress Bar + Time Label Row
    GtkWidget *prog_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    ctrl->progress_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 100.0, 1.0);
    gtk_scale_set_draw_value(GTK_SCALE(ctrl->progress_scale), FALSE);
    gtk_widget_set_hexpand(ctrl->progress_scale, TRUE);
    g_signal_connect(ctrl->progress_scale, "value-changed", G_CALLBACK(on_progress_value_changed), ctrl);

    ctrl->time_label = gtk_label_new("00:00.0 / 00:00.0");
    gtk_box_pack_start(GTK_BOX(prog_box), ctrl->progress_scale, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(prog_box), ctrl->time_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(panel), prog_box, FALSE, FALSE, 0);

    // Video Transport Controls: Play/Pause, Replay, Regenerate MP4
    GtkWidget *btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_halign(btn_box, GTK_ALIGN_CENTER);

    ctrl->play_pause_btn = gtk_button_new_with_label("▶ Play");
    ctrl->replay_btn = gtk_button_new_with_label("↺ Replay");
    ctrl->regen_btn = gtk_button_new_with_label("⟳ Regenerate");

    g_signal_connect(ctrl->play_pause_btn, "clicked", G_CALLBACK(on_play_pause_clicked), ctrl);
    g_signal_connect(ctrl->replay_btn, "clicked", G_CALLBACK(on_replay_clicked), ctrl);
    g_signal_connect(ctrl->regen_btn, "clicked", G_CALLBACK(on_regen_clicked), ctrl);

    gtk_box_pack_start(GTK_BOX(btn_box), ctrl->play_pause_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btn_box), ctrl->replay_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btn_box), ctrl->regen_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(panel), btn_box, FALSE, FALSE, 2);

    // Video Player Status / Error Feedback Label
    ctrl->video_status_label = gtk_label_new(NULL);
    gtk_label_set_line_wrap(GTK_LABEL(ctrl->video_status_label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(ctrl->video_status_label), 46);
    gtk_label_set_markup(GTK_LABEL(ctrl->video_status_label),
        "<span foreground='#7f8c8d' size='small'>Ready — operations will be recorded automatically.</span>");
    gtk_widget_set_halign(ctrl->video_status_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(panel), ctrl->video_status_label, FALSE, FALSE, 2);

    // Chronological Operation Log Header
    GtkWidget *log_hdr = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(log_hdr),
        "<span size='small' weight='bold' foreground='#34495e'>Chronological Operation History:</span>");
    gtk_widget_set_halign(log_hdr, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(panel), log_hdr, FALSE, FALSE, 0);

    // Scrollable Operation History List
    ctrl->history_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ctrl->history_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(ctrl->history_scroll, TRUE);
    gtk_widget_set_size_request(ctrl->history_scroll, -1, 110);

    ctrl->history_list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_add(GTK_CONTAINER(ctrl->history_scroll), ctrl->history_list_box);
    gtk_box_pack_start(GTK_BOX(panel), ctrl->history_scroll, TRUE, TRUE, 0);

    return panel;
}

void cleanup_all_playback_resources(void) {
    for (int i = 0; i < g_ctrl_count; i++) {
        struct HistoryPlaybackCtrl *ctrl = g_all_ctrls[i];
        if (!ctrl) continue;
        close_player_reader(ctrl);
        wchar_t wPlay[512];
        MultiByteToWideChar(CP_UTF8, 0, ctrl->reader_mp4_path, -1, wPlay, 512);
        DeleteFileW(wPlay);
    }
}
