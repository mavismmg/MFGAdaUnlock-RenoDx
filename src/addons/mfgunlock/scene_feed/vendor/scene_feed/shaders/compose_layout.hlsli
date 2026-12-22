// Shared by compose.hlsl and live_compose.cpp. Buffer offsets are in 32-bit words.
// The two audit halves cover the active decode and the comparison.
#define AUDIT_BLOCK 8u
#define MAX_HYPOTHESES 32
#define HYPOTHESIS_WORD 8u
#define SUM_WORDS (2u * (HYPOTHESIS_WORD + MAX_HYPOTHESES))
#define ORIENT_EDGE 0.150000

// Eight by eight samples per group. Each fit stores the upper triangle,
// the right-hand side and four measurements for each group.
#define FIT_COLUMNS 128u
#define FIT_ROWS 72u
#define FIT_GROUPS_X (FIT_COLUMNS / 8u)
#define FIT_GROUPS (FIT_GROUPS_X * (FIT_ROWS / 8u))
#define FIT_WORDS 81
#define FIT_ROUNDS 4u
#define MODEL_WORDS 16u
#define COUNTS_WORD (FIT_ROUNDS * MODEL_WORDS)
#define LAST_WORD 96u
#define PARTIALS_WORD (LAST_WORD + 32u)
#define JUDGE_COLUMNS 160u
#define JUDGE_ROWS 90u
#define FLOW_COLUMNS (FIT_COLUMNS / 2u)
#define FLOW_ROWS (FIT_ROWS / 2u)
#define FLOW_WORD (PARTIALS_WORD + FIT_GROUPS * FIT_WORDS)

// The picture's layers (flat2d.1): LAYERS motions of three words each, the round's winning place, how many places the
// camera and the layers told, then, a tile of the luma at a time, what each choice costs there (two to a word), the
// tile's choice, and its neighbours' choices.
#define LAYERS 6u
#define LAYER_CHOICES (LAYERS + 2u)
// The votes' rounds beside 0 to LAYERS - 1 (LayerVoteCS), and what a round of the second vote adds to its number.
#define LAYER_START 16u
#define LAYER_TELL 17u
#define LAYER_AGAIN 18u
#define LAYER_SECOND 32u
#define LAYER_COLUMNS 480u
#define LAYER_ROWS 270u
#define LAYER_TILE 4u
#define LAYER_WORD (FLOW_WORD + FLOW_COLUMNS * FLOW_ROWS * 3u)
#define LAYER_WIN_WORD (LAYER_WORD + LAYERS * 3u)
#define LAYER_TOLD_WORD (LAYER_WIN_WORD + 1u)
#define LAYER_COST_WORD (LAYER_TOLD_WORD + 2u)
#define LAYER_PICK_WORD (LAYER_COST_WORD + LAYER_COLUMNS * LAYER_ROWS * (LAYER_CHOICES / 2u))
#define LAYER_MASK_WORD (LAYER_PICK_WORD + LAYER_COLUMNS * LAYER_ROWS)
#define LAYER_END_WORD (LAYER_MASK_WORD + LAYER_COLUMNS * LAYER_ROWS)
