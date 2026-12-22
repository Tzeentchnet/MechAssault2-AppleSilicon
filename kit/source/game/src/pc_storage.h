#pragma once
#include <stddef.h>
#include <wchar.h>
#ifdef __cplusplus
extern "C" {
#endif
int ma2_pc_settings_path(const char *defaults, char *path, size_t capacity);
void ma2_pc_storage_initialize(const char *game_directory);
/* Copies missing files only; existing saves are never replaced. */
int ma2_pc_copy_missing(const char *source, const char *destination);
/* FT-RT: removes stale <cache>\PC2-* namespace folders, keeping the newest `keep` besides the current one.
 * Returns the number of folders removed. Never touches UserData, TitleData or reparse points. */
int ma2_pc_prune_cache_namespaces(const char *cache_directory, const char *current_namespace, int keep);
/* pc_settings.ini written whole (a crash or a full disk never leaves it half written). put writes one key (value NULL deletes
 * it, key NULL deletes the section) with one atomic replace; begin ... end batches many puts into one replace (nests; holds a
 * lock, so end on the same thread). Each returns 0 when the file kept its old contents (one log line from end). */
int ma2_pc_ini_begin(const char *ini);
int ma2_pc_ini_put(const char *ini, const char *section, const char *key, const char *value);
int ma2_pc_ini_end(const char *ini);
/* 1 = reads as an ini, 0 = damaged (empty, zero-filled, no [section]), -1 = absent. */
int ma2_pc_ini_whole(const wchar_t *path);
/* A damaged ini is restored from <ini>.ma2bak or removed (the caller recreates it from the defaults). 1 = changed. */
int ma2_pc_ini_repair(const char *ini);
#ifdef __cplusplus
}
#endif
