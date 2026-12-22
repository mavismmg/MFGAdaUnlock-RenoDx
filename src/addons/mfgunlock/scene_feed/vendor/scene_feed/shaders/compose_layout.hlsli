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
