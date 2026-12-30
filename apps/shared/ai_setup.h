#pragma once

// Traditional Chinese localization keys. Topics and lines are zero-based.
// A null return denotes an invalid topic or the end of a prompt.
#ifdef __cplusplus
extern "C" {
#endif

enum {
    NBTV_AI_CHOOSE,
    NBTV_AI_MUSE,
    NBTV_AI_CLAUDE_TRIAL,
    NBTV_AI_CLAUDE_FIXED,
    NBTV_AI_LOCAL,
    NBTV_AI_HTTP,
    NBTV_AI_TROUBLESHOOT,
    NBTV_AI_GUIDE_COUNT
};

const char *nbtv_ai_guide_title(int topic);
const char *nbtv_ai_guide_hint(int topic);
const char *nbtv_ai_guide_line(int topic, int index);

#ifdef __cplusplus
}
#endif
