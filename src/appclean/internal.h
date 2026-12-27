#ifndef AFE_APPCLEAN_INTERNAL_H
#define AFE_APPCLEAN_INTERNAL_H

#include "appclean.h"
#include "../nav.h"

typedef struct {
    char bundle_id[256];
    char name[AFE_NAME_MAX];
    char bundle_name[AFE_NAME_MAX];
    char localized_name[AFE_NAME_MAX];
    char executable[256];
    char version[128];
    char bundle_version[128];
    char package_type[64];
    char signing_id[256];
    char team_id[128];
    char application_identifier[256];
    char app_groups[AFE_APPCLEAN_MAX_GROUPS][256];
    int app_group_count;
    char keychain_groups[AFE_APPCLEAN_MAX_GROUPS][256];
    int keychain_group_count;
    bool sandboxed;
    bool adhoc;
    bool found;
} afe_appclean_bundle_info;

typedef struct {
    char signing_id[256];
    char team_id[128];
} afe_appclean_container_owner;

/* 平台层（platform_mac.c / platform_none.c）。 */
bool afe_appclean_platform_read_bundle(const char *bundle_path, afe_appclean_bundle_info *out);
bool afe_appclean_platform_read_signature(const char *bundle_path, afe_appclean_bundle_info *out);
bool afe_appclean_platform_read_launch_agent(const char *plist_path, char *label, size_t label_cap,
                                             char *program, size_t program_cap);
bool afe_appclean_platform_read_container_metadata(const char *plist_path, char *identifier, size_t id_cap,
                                                   afe_appclean_container_owner *owners, int max_owners,
                                                   int *owner_count);
int afe_appclean_platform_running_pids(const char *app_path, int *pids, int cap, bool *includes_self);
int afe_appclean_platform_running_apps(char (**paths)[AFE_PATH_MAX], bool *incomplete);
int afe_appclean_platform_quit_running(const char *app_path, int wait_ms);
bool afe_appclean_platform_bootout(const char *label, char *err, size_t cap);

/* 模块内部的字符串和路径工具（core.c）。 */
bool appclean_streq(const char *a, const char *b);
bool appclean_ends_with_ci(const char *s, const char *suffix);
bool appclean_path_within(const char *path, const char *root);
void appclean_path_parent(const char *path, char *out, size_t cap);
void appclean_path_join(char *out, size_t cap, const char *dir, const char *name);
void appclean_realpath_or_norm(const char *path, char *out, size_t cap);
uint64_t appclean_now_ms(void);

/* identity.c。 */
typedef struct {
    char bundle_id[256];
    char path[AFE_PATH_MAX];
    uint64_t dev, ino;
} afe_appclean_installed_helper;

typedef struct afe_appclean_installed {
    afe_appclean_installed_helper *helpers;
    char path[AFE_PATH_MAX];
    char name[AFE_NAME_MAX];
    char bundle_id[256];
    char signing_id[256];
    char team_id[128];
    char vendor[128];
    int helper_count;
    char app_groups[AFE_APPCLEAN_INDEX_GROUPS][256];
    int app_group_count;
    uint64_t dev, ino;
} afe_appclean_installed;

bool appclean_read_identity(const char *app_path, afe_appclean_identity *out, bool with_signature);
int appclean_scan_installed(const afe_appclean_env *env, const afe_appclean_identity *selected,
                            afe_appclean_installed **out, bool *incomplete,
                            char *reason, size_t reason_cap);
void appclean_installed_free(afe_appclean_installed *apps, int count);
int appclean_container_metadata_verdict(const char *container_path, const afe_appclean_identity *app,
                                        const char *expected_id);
bool appclean_launch_agent_read(const char *plist_path, char *label, size_t label_cap,
                                char *program, size_t program_cap);
void appclean_identity_add_group(char groups[][256], int *count, int max, const char *group);
void appclean_identity_add_helper(afe_appclean_identity *id, const char *bundle_id, const char *name,
                                  const char *path);
bool appclean_identity_has_id(const afe_appclean_identity *id, const char *bundle_id);
bool appclean_identity_is_browser(const afe_appclean_identity *id);
void appclean_identity_vendor(const afe_appclean_identity *id, char *out, size_t cap);

#endif /* AFE_APPCLEAN_INTERNAL_H */
