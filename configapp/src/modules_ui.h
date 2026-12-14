#ifndef CONFIGAPP_MODULES_UI_H
#define CONFIGAPP_MODULES_UI_H

#include <stdbool.h>
#include <stdint.h>

#define MOD_MAX_COUNT    32
#define MOD_MAX_SETTINGS 16
#define MOD_MAX_ACTIONS  8

enum mod_setting_type {
    MOD_SET_BOOL = 0,
    MOD_SET_TEXT,
    MOD_SET_PASSWORD,
    MOD_SET_SELECT,
    MOD_SET_INT
};

struct mod_setting_def {
    char                  key[48];
    enum mod_setting_type type;
    char                  label[64];
    char                  label_ko[64];
    char                  def_val[128];
    char                  extra[192]; /* comma-separated options for select, or min|max|step for int */
    char                  value[192];
};

struct mod_action_def {
    char key[48];
    char label[64];
    char label_ko[64];
    char auto_trigger[48]; /* Saved as auto.<key> in config.ini */
};

struct mod_entry {
    char id[64];
    char name[64];
    char name_ko[64];
    char description[128];
    char description_ko[128];
    char targets[128];
    char version[32];
    char dir[320];
    bool enabled;
    char status[128];
    struct mod_setting_def settings[MOD_MAX_SETTINGS];
    int                    num_settings;
    struct mod_action_def  actions[MOD_MAX_ACTIONS];
    int                    num_actions;
};

/* Callback provided by ConfigApp main.c */
struct mod_ui_host {
    bool (*is_korean)(void);
    void (*show_toast)(const char *msg, int ms);
    void (*open_osk)(const char *title, const char *initial);
    void (*draw_header)(const char *title, const char *icon);
};

void mod_ui_init(const struct mod_ui_host *host);
void mod_ui_scan(void);
int  mod_ui_count(void);
const struct mod_entry *mod_ui_get(int idx);

bool mod_ui_is_open(void);
void mod_ui_open(int idx);
void mod_ui_close(void);
void mod_ui_render(void);
void mod_ui_handle_btn(uint32_t btn);
void mod_ui_on_osk_commit(const char *text);

#endif /* CONFIGAPP_MODULES_UI_H */
