#ifndef MEUI_VIDEO_PLAYER_H
#define MEUI_VIDEO_PLAYER_H

#include <stdint.h>
#include <stdbool.h>

enum video_category {
    VID_CAT_LOCAL = 0,
    VID_CAT_MOVIE = 1,
    VID_CAT_TVSHOW = 2,
    VID_CAT_MUSICVID = 3
};

struct video_item {
    char                path[384];
    char                rb_path[384];
    char                title[128];
    char                tv_show[128];
    int                 season;
    int                 episode;
    uint32_t            duration_ms;
    enum video_category category;
};

struct video_playback_status {
    bool     active;
    bool     playing;
    bool     eof;
    int64_t  pos_ms;
    int64_t  dur_ms;
    int      width;
    int      height;
    char     title[128];
};

void videos_init(void);
void videos_shutdown(void);
void videos_scan(void);
int  videos_count(void);
int  videos_total_count(void);
int  videos_count_by_category(enum video_category cat);
void videos_set_category_filter(int cat_filter); /* -1 = all */
int  videos_get_category_filter(void);
const struct video_item *videos_get(int idx);

bool video_player_open(const struct video_item *item, int volume_pct);
void video_player_close(void);
void video_player_toggle_pause(void);
void video_player_seek_delta_ms(int64_t delta_ms);
void video_player_set_volume(int vol_pct);
bool video_player_is_active(void);
void video_player_get_status(struct video_playback_status *out);

/**
 * Copies the latest decoded 480x360 RGB565 frame into dst_480x360 (if available).
 * Returns true if a valid frame was copied.
 */
bool video_player_copy_frame(uint16_t *dst_480x360);

#endif /* MEUI_VIDEO_PLAYER_H */
