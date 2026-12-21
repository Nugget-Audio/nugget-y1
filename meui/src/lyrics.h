#ifndef MEUI_LYRICS_H
#define MEUI_LYRICS_H

#include <stdbool.h>
#include <stdint.h>

#define MEUI_LYRICS_MAX_LINES 1024

struct lyric_line {
    uint32_t time_ms;
    char    *text;
};

struct lyric_doc {
    struct lyric_line *lines;
    int                count;
    bool               synced;
    int                loaded_track_idx;
};

void lyrics_init(struct lyric_doc *doc);
void lyrics_free(struct lyric_doc *doc);
bool lyrics_load_for_file(struct lyric_doc *doc, int track_idx, const char *audio_path);
int  lyrics_active_index(const struct lyric_doc *doc, uint32_t pos_ms, uint32_t dur_ms);

#endif /* MEUI_LYRICS_H */
