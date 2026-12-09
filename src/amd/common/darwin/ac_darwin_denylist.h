/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Pure-C per-process Vulkan denylist policy and bundled-ICD self-delegation
 * for Garnet RADV on Darwin. Fail-open to RADV on missing or malformed JSON.
 */
#ifndef AC_DARWIN_DENYLIST_H
#define AC_DARWIN_DENYLIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ACD_DENYLIST_SYSTEM_PATH "/Library/Application Support/Garnet/vulkan-denylist.json"
#define ACD_DENYLIST_USER_REL    "Library/Application Support/Garnet/vulkan-denylist.json"
#define ACD_DENYLIST_SYSTEM_MVK  "/usr/local/lib/libMoltenVK.dylib"
#define ACD_DENYLIST_MAX_FILE    (1024u * 1024u)

typedef void (*acd_vk_void_fn)(void);
typedef int32_t (*acd_vk_negotiate_fn)(uint32_t *pSupportedVersion);
typedef acd_vk_void_fn (*acd_vk_gipa_fn)(void *instance, const char *pName);
typedef acd_vk_void_fn (*acd_vk_gpdpa_fn)(void *instance, const char *pName);

struct acd_process_identity {
   char bundle_id[256];
   char executable_path[1024];
   char basename[256];
   char bundle_root[1024];
};

struct acd_icd_delegate {
   bool denylisted;
   bool loaded;
   char delegate_path[1024];
   void *dl_handle;
   acd_vk_negotiate_fn negotiate_version;
   acd_vk_gipa_fn get_instance_proc_addr;
   acd_vk_gpdpa_fn get_physical_device_proc_addr;
};

/* Pure JSON matching against { "version": 1, "denied": [{ "bundleId", "executablePath", "basename" }] }.
 * Sets *parse_ok to true iff json is syntactically valid and has a JSON object root.
 * Malformed JSON always fails open (returns false, *parse_ok = false). */
bool acd_denylist_json_matches(const char *json, size_t len,
                               const struct acd_process_identity *id,
                               bool *parse_ok);

/* Reads path (bounded to ACD_DENYLIST_MAX_FILE) and checks against id.
 * Missing, unreadable, or malformed files fail open (return false). */
bool acd_denylist_file_matches(const char *path,
                               const struct acd_process_identity *id);

/* Evaluates fallback env var ("1") + system JSON + user JSON. */
bool acd_denylist_evaluate(const struct acd_process_identity *id,
                           const char *fallback_env,
                           const char *system_json_path,
                           const char *user_json_path);

/* Parses ICD.library_path from a Khronos ICD manifest JSON string. */
bool acd_denylist_parse_icd_json_library_path(const char *json, size_t len,
                                              char *out_path, size_t out_cap);

/* Resolves the app's fallback ICD path in deterministic priority order:
 *   1. <bundle_root>/Contents/Resources/vulkan/icd.d JSON manifests -> ICD.library_path
 *   2. <bundle_root>/Contents/Frameworks/libMoltenVK.dylib
 *   3. system_fallback_path (e.g. /usr/local/lib/libMoltenVK.dylib)
 * Never resolves to self_path or libvulkan_radeon.dylib. */
bool acd_denylist_resolve_fallback_icd(const char *bundle_root,
                                       const char *system_fallback_path,
                                       const char *self_path,
                                       char *out_path, size_t out_cap);

/* dlopen()s icd_path and resolves vk_icd* symbols into out, guarding against self-recursion. */
bool acd_denylist_load_delegate(const char *icd_path,
                                const void *self_gipa_sym,
                                struct acd_icd_delegate *out);

void acd_denylist_unload_delegate(struct acd_icd_delegate *d);

/* Populates current process identity (CFBundle + _NSGetExecutablePath on Darwin). */
void acd_denylist_detect_process_identity(struct acd_process_identity *out);

/* Cached once per process via pthread_once. Never NULL. */
const struct acd_icd_delegate *acd_denylist_get_process_delegate(const void *self_gipa_sym);

#ifdef __cplusplus
}
#endif

#endif /* AC_DARWIN_DENYLIST_H */
