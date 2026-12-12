#ifndef COMMON_H
#define COMMON_H

#include <gtk/gtk.h>
#include <stdlib.h>
#include <string.h>
#include <cairo.h>
#include <ctype.h>
#include <math.h>
#include <time.h>

#define HASH_SIZE 10
#define ANIMATION_STEPS 20
#define ANIMATION_SPEED 20
#define MAX_HISTORY_OPS 256

// --- Data Structure Identifiers ---
typedef enum {
    DS_LINKED_LIST = 0,
    DS_STACK,
    DS_QUEUE,
    DS_AVL,
    DS_HASH
} DataStructureType;

// --- Operation Types for Historical Playback ---
typedef enum {
    OP_LL_INS_HEAD = 1,
    OP_LL_INS_TAIL,
    OP_LL_INS_POS,
    OP_LL_DEL_HEAD,
    OP_LL_DEL_TAIL,
    OP_LL_DEL_POS,
    OP_LL_SEARCH,

    OP_STACK_PUSH,
    OP_STACK_POP,
    OP_STACK_PEEK,

    OP_QUEUE_ENQUEUE,
    OP_QUEUE_DEQUEUE,
    OP_QUEUE_PEEK,

    OP_AVL_INSERT,
    OP_AVL_DELETE,

    OP_HASH_INSERT,
    OP_HASH_SEARCH
} OpType;

// --- Recorded Operation Entry ---
typedef struct {
    int seq_num;
    char timestamp[16];
    OpType op_type;
    int val;
    int aux;       // position (LL), bucket index (Hash), or rotation type (AVL)
    int found;     // 1 if search found / rotation code
    char desc[128];
} HistoryOp;

// --- Data Structures ---
struct Node {
    int data;
    struct Node* next;
};

struct Queue {
    struct Node *front, *rear;
};

struct AvlNode {
    int data;
    struct AvlNode *left;
    struct AvlNode *right;
    int height;
    double x, y;
    double target_x, target_y;
};

// Forward declaration of Historical Playback Context
struct HistoryPlaybackCtrl;

// --- GUI Structures ---
struct CommonControls {
    GtkWidget *value_entry;
    GtkWidget *pos_entry;
    GtkWidget *status_label;
    GtkWidget *drawing_area;
    DataStructureType ds_type;
    struct HistoryPlaybackCtrl *playback;
};

// --- Helpers ---
void update_status(GtkWidget *label, const char *msg, GtkWidget *area);
int get_integer_input(GtkWidget *entry);

// --- Historical Playback API ---
GtkWidget* create_playback_panel(struct CommonControls *c, DataStructureType ds_type);
void record_operation(struct CommonControls *c, OpType op_type, int val, int aux, int found, const char *desc);
void cleanup_all_playback_resources(void);

// --- Page Creators ---
GtkWidget* create_ll_page();
GtkWidget* create_stack_page();
GtkWidget* create_queue_page();
GtkWidget* create_avl_page();
GtkWidget* create_hash_page();

#endif
