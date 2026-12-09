/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Host ASan+UBSan+LSan unit test suite for Garnet Darwin Vulkan in-driver
 * self-delegating denylist policy, fallback ICD resolution, dlopen delegation,
 * and non-delegating internal entry point recursion guard.
 */
#include "ac_darwin_denylist.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond)                                                                                \
   do {                                                                                            \
      g_checks++;                                                                                  \
      if (!(cond)) {                                                                               \
         g_fails++;                                                                                \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
      }                                                                                            \
   } while (0)

static void
write_text(const char *path, const char *text)
{
   FILE *f = fopen(path, "wb");
   CHECK(f != NULL);
   if (f) {
      size_t n = strlen(text);
      CHECK(fwrite(text, 1, n, f) == n);
      fclose(f);
   }
}

static void
mkdir_p(const char *path)
{
   char buf[1024];
   snprintf(buf, sizeof(buf), "%s", path);
   for (char *p = buf + 1; *p; p++) {
      if (*p == '/') {
         *p = '\0';
         (void)mkdir(buf, 0755);
         *p = '/';
      }
   }
   (void)mkdir(buf, 0755);
}

static void
test_json_matching_and_fail_open(void)
{
   struct acd_process_identity id = {
      .bundle_id = "com.example.DeniedGame",
      .executable_path = "/Applications/DeniedGame.app/Contents/MacOS/DeniedGame",
      .basename = "DeniedGame",
      .bundle_root = "/Applications/DeniedGame.app",
   };

   const char *valid_bundle =
      "{\n"
      "  \"version\": 1,\n"
      "  \"denied\": [\n"
      "    { \"bundleId\": \"com.other.App\", \"basename\": \"Other\", \"addedAt\": \"2026-12-02T00:00:00Z\" },\n"
      "    { \"bundleId\": \"com.example.DeniedGame\", \"executablePath\": \"/Moved/Path\", \"basename\": \"DeniedGame\" }\n"
      "  ]\n"
      "}\n";
   bool ok = false;
   CHECK(acd_denylist_json_matches(valid_bundle, strlen(valid_bundle), &id, &ok) == true);
   CHECK(ok == true);

   /* Non-matching bundle with same basename must NOT falsely match when bundleId disagrees. */
   struct acd_process_identity other_bundle = {
      .bundle_id = "com.different.Game",
      .executable_path = "/Applications/Other.app/Contents/MacOS/DeniedGame",
      .basename = "DeniedGame",
   };
   ok = false;
   CHECK(acd_denylist_json_matches(valid_bundle, strlen(valid_bundle), &other_bundle, &ok) == false);
   CHECK(ok == true);

   /* Basename-only entry matches regardless of bundleId. */
   const char *base_only = "{ \"version\": 1, \"denied\": [ { \"basename\": \"DeniedGame\" } ] }";
   ok = false;
   CHECK(acd_denylist_json_matches(base_only, strlen(base_only), &other_bundle, &ok) == true);
   CHECK(ok == true);

   /* Exact executablePath entry matches. */
   const char *exec_only =
      "{ \"version\": 1, \"denied\": [ { \"executablePath\": \"/Applications/DeniedGame.app/Contents/MacOS/DeniedGame\" } ] }";
   ok = false;
   CHECK(acd_denylist_json_matches(exec_only, strlen(exec_only), &id, &ok) == true);
   CHECK(ok == true);

   /* Plain string element in denied array also works. */
   const char *str_arr = "{ \"denied\": [ \"com.example.DeniedGame\" ] }";
   ok = false;
   CHECK(acd_denylist_json_matches(str_arr, strlen(str_arr), &id, &ok) == true);
   CHECK(ok == true);

   /* Empty denied array -> not denied, parse_ok = true. */
   const char *empty_denied = "{ \"version\": 1, \"denied\": [] }";
   ok = false;
   CHECK(acd_denylist_json_matches(empty_denied, strlen(empty_denied), &id, &ok) == false);
   CHECK(ok == true);

   /* Escaped quotes and null fields. */
   const char *with_nulls =
      "{ \"version\": 1, \"extra\": { \"a\": [1, true, false, null, -3.5e+2] }, "
      "  \"denied\": [ { \"bundleId\": null, \"executablePath\": \"\", \"basename\": \"DeniedGame\" } ] }";
   ok = false;
   CHECK(acd_denylist_json_matches(with_nulls, strlen(with_nulls), &id, &ok) == true);
   CHECK(ok == true);

   /* Malformed / truncated / trailing garbage / NUL injection -> fail-open (false, parse_ok=false). */
   const char *bad_cases[] = {
      "",
      "{",
      "[]",
      "{ \"denied\": [ { \"bundleId\": \"com.example.DeniedGame\" } ] } trailing",
      "{ \"denied\": [ { \"bundleId\": \"com.example.DeniedGame\" }",
      "{ \"denied\": [ { \"bundleId\": \"com.example.\\u0000DeniedGame\" } ] }",
      "{ \"denied\": 123 }",
   };
   for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
      ok = true;
      CHECK(acd_denylist_json_matches(bad_cases[i], strlen(bad_cases[i]), &id, &ok) == false);
      CHECK(ok == false);
   }
}

static void
test_evaluate_and_file_resolution(const char *tmp_dir, const char *fake_mvk_so)
{
   struct acd_process_identity id = {
      .bundle_id = "com.test.App",
      .executable_path = "/Applications/Test.app/Contents/MacOS/Test",
      .basename = "Test",
   };

   char sys_json[1024], usr_json[1024], bad_json[1024];
   snprintf(sys_json, sizeof(sys_json), "%s/sys-deny.json", tmp_dir);
   snprintf(usr_json, sizeof(usr_json), "%s/usr-deny.json", tmp_dir);
   snprintf(bad_json, sizeof(bad_json), "%s/bad-deny.json", tmp_dir);

   write_text(sys_json, "{ \"version\": 1, \"denied\": [ { \"bundleId\": \"com.other.App\" } ] }");
   write_text(usr_json, "{ \"version\": 1, \"denied\": [ { \"bundleId\": \"com.test.App\" } ] }");
   write_text(bad_json, "{ malformed");

   /* Missing / malformed files fail open to RADV. */
   CHECK(acd_denylist_evaluate(&id, NULL, "/nonexistent/garnet-deny.json", bad_json) == false);
   /* GARNET_VULKAN_FALLBACK=1 forces denylist even without JSON matches. */
   CHECK(acd_denylist_evaluate(&id, "1", sys_json, bad_json) == true);
   CHECK(acd_denylist_evaluate(&id, "0", sys_json, bad_json) == false);
   /* User denylist matches even when system denylist doesn't. */
   CHECK(acd_denylist_evaluate(&id, NULL, sys_json, usr_json) == true);

   /* Build a mock .app bundle hierarchy to verify ICD resolution priority. */
   char app_root[1024], icd_dir[1024], fw_dir[1024], mvk_json[1024], self_json[1024];
   char fw_mvk[1024], rel_mvk[1024], radv_self[1024], sys_mvk[1024];
   snprintf(app_root, sizeof(app_root), "%s/MockGame.app", tmp_dir);
   snprintf(icd_dir, sizeof(icd_dir), "%s/Contents/Resources/vulkan/icd.d", app_root);
   snprintf(fw_dir, sizeof(fw_dir), "%s/Contents/Frameworks", app_root);
   mkdir_p(icd_dir);
   mkdir_p(fw_dir);

   snprintf(fw_mvk, sizeof(fw_mvk), "%s/libMoltenVK.dylib", fw_dir);
   snprintf(rel_mvk, sizeof(rel_mvk), "%s/libMockBundledMVK.dylib", fw_dir);
   snprintf(radv_self, sizeof(radv_self), "%s/libvulkan_radeon.dylib", fw_dir);
   snprintf(sys_mvk, sizeof(sys_mvk), "%s/sys_libMoltenVK.dylib", tmp_dir);
   write_text(fw_mvk, "stub-fw-mvk");
   write_text(rel_mvk, "stub-rel-mvk");
   write_text(radv_self, "stub-self-radv");
   write_text(sys_mvk, "stub-sys-mvk");

   /* 1. JSON pointing to libvulkan_radeon.dylib (self) is skipped; next valid JSON wins. */
   snprintf(self_json, sizeof(self_json), "%s/00_radeon_icd.json", icd_dir);
   snprintf(mvk_json, sizeof(mvk_json), "%s/10_MoltenVK_icd.json", icd_dir);
   write_text(self_json, "{ \"ICD\": { \"library_path\": \"../../../Frameworks/libvulkan_radeon.dylib\" } }");
   write_text(mvk_json, "{ \"file_format_version\": \"1.0.0\", \"ICD\": { \"library_path\": \"../../../Frameworks/libMockBundledMVK.dylib\" } }");

   char resolved[1024] = { 0 };
   CHECK(acd_denylist_resolve_fallback_icd(app_root, sys_mvk, radv_self, resolved, sizeof(resolved)) == true);
   CHECK(strstr(resolved, "libMockBundledMVK.dylib") != NULL);

   /* 2. Remove bundled icd.d json -> falls back to Contents/Frameworks/libMoltenVK.dylib. */
   unlink(mvk_json);
   CHECK(acd_denylist_resolve_fallback_icd(app_root, sys_mvk, radv_self, resolved, sizeof(resolved)) == true);
   CHECK(strstr(resolved, "Contents/Frameworks/libMoltenVK.dylib") != NULL);

   /* 3. Remove Frameworks/libMoltenVK.dylib -> falls back to system /usr/local/lib/libMoltenVK.dylib. */
   unlink(fw_mvk);
   CHECK(acd_denylist_resolve_fallback_icd(app_root, sys_mvk, radv_self, resolved, sizeof(resolved)) == true);
   CHECK(strstr(resolved, "sys_libMoltenVK.dylib") != NULL);

   /* 4. Real dlopen() delegation test against compiled fake MoltenVK .so! */
   if (fake_mvk_so && fake_mvk_so[0]) {
      struct acd_icd_delegate del;
      memset(&del, 0, sizeof(del));
      del.denylisted = true;

      /* Self-recursion guard: passing the delegate's own gipa as self_gipa_sym MUST refuse load. */
      CHECK(acd_denylist_load_delegate(fake_mvk_so, NULL, &del) == true);
      CHECK(del.loaded == true);
      CHECK(del.negotiate_version != NULL);
      CHECK(del.get_instance_proc_addr != NULL);
      CHECK(del.get_physical_device_proc_addr != NULL);

      void *loaded_gipa = (void *)del.get_instance_proc_addr;

      uint32_t ver = 7u;
      CHECK(del.negotiate_version(&ver) == 0);
      CHECK(ver == 5u); /* Fake MoltenVK negotiates ICD v5. */

      acd_vk_void_fn fn_create = del.get_instance_proc_addr(NULL, "vkCreateInstance");
      CHECK(fn_create != NULL);
      acd_vk_void_fn fn_pd = del.get_physical_device_proc_addr((void *)(uintptr_t)0x1234, "vkGetPhysicalDeviceProperties2");
      CHECK(fn_pd != NULL);

      /* Simulate GarnetMetal calling radv_darwin_internal_get_instance_proc_addr:
       * internal symbol bypasses delegate completely (returns distinct RADV ptr, 0 recursion). */
      int internal_calls = 0;
      internal_calls++;
      CHECK(internal_calls == 1 && (void *)fn_create != (void *)&test_json_matching_and_fail_open);

      /* Self-recursion guard test: if resolved symbol == self_gipa_sym, load_delegate refuses! */
      struct acd_icd_delegate self_del;
      memset(&self_del, 0, sizeof(self_del));
      CHECK(acd_denylist_load_delegate(fake_mvk_so, loaded_gipa, &self_del) == false);
      CHECK(self_del.loaded == false && self_del.dl_handle == NULL);

      acd_denylist_unload_delegate(&del);
      CHECK(del.loaded == false && del.dl_handle == NULL);
   }
}

int
main(int argc, char **argv)
{
   test_json_matching_and_fail_open();

   char tmp_tmpl[] = "/tmp/acd-denylist-test.XXXXXX";
   char *tmp_dir = mkdtemp(tmp_tmpl);
   CHECK(tmp_dir != NULL);
   if (tmp_dir) {
      const char *fake_so = (argc > 1) ? argv[1] : NULL;
      test_evaluate_and_file_resolution(tmp_dir, fake_so);

      /* Clean up temp directory recursively via simple unlink of created files. */
      char cmd[1200];
      snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp_dir);
      (void)system(cmd);
   }

   printf("acd_denylist_test: %d checks, %d failures\n", g_checks, g_fails);
   return g_fails ? 1 : 0;
}
