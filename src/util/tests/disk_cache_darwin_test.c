/*
 * SPDX-License-Identifier: MIT
 *
 * Host unit test for Darwin sandbox shader cache directory resolution in
 * src/util/disk_cache_os.c.
 */
#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "util/blob.h"
#include "util/compress.h"
#include "util/crc32.h"
#include "util/disk_cache_os.h"
#include "util/os_misc.h"
#include "util/ralloc.h"
#include "util/rand_xor.h"
#include "util/u_debug.h"
#include "util/u_printf.h"

/* Minimal option/helper bindings so disk_cache_os.c links standalone. */
size_t
u_printf_length(const char *fmt, va_list untouched_args)
{
   va_list args;
   va_copy(args, untouched_args);
   int len = vsnprintf(NULL, 0, fmt, args);
   va_end(args);
   return len > 0 ? (size_t)len : 0;
}

const char *
os_get_option(const char *name)
{
   return getenv(name);
}

const char *
os_get_option_secure(const char *name)
{
   return getenv(name);
}

bool
debug_get_bool_option(const char *name, bool dfault)
{
   const char *str = os_get_option(name);
   if (str == NULL)
      return dfault;
   if (!strcmp(str, "0") || !strcasecmp(str, "n") || !strcasecmp(str, "no") ||
       !strcasecmp(str, "f") || !strcasecmp(str, "false"))
      return false;
   if (!strcmp(str, "1") || !strcasecmp(str, "y") || !strcasecmp(str, "yes") ||
       !strcasecmp(str, "t") || !strcasecmp(str, "true"))
      return true;
   return dfault;
}

/* Unreachable stubs for disk_cache_os.c I/O helpers not exercised here. */
void blob_init(struct blob *blob) { (void)blob; abort(); }
bool blob_write_bytes(struct blob *blob, const void *bytes, size_t to_write) { (void)blob; (void)bytes; (void)to_write; abort(); }
bool blob_write_uint32(struct blob *blob, uint32_t value) { (void)blob; (void)value; abort(); }
void blob_reader_init(struct blob_reader *blob, const void *data, size_t size) { (void)blob; (void)data; (void)size; abort(); }
const void *blob_read_bytes(struct blob_reader *blob, size_t size) { (void)blob; (void)size; abort(); }
uint32_t blob_read_uint32(struct blob_reader *blob) { (void)blob; abort(); }
bool foz_prepare(struct foz_db *foz_db, char *cache_path) { (void)foz_db; (void)cache_path; abort(); }
void *foz_read_entry(struct foz_db *foz_db, const uint8_t *cache_key_160bit, size_t *size) { (void)foz_db; (void)cache_key_160bit; (void)size; abort(); }
bool foz_write_entry(struct foz_db *foz_db, const uint8_t *cache_key_160bit, const void *blob, size_t size) { (void)foz_db; (void)cache_key_160bit; (void)blob; (void)size; abort(); }
bool mesa_cache_db_multipart_open(struct mesa_cache_db_multipart *db, const char *cache_path) { (void)db; (void)cache_path; abort(); }
void *mesa_cache_db_multipart_read_entry(struct mesa_cache_db_multipart *db, const uint8_t *cache_key_160bit, size_t *size) { (void)db; (void)cache_key_160bit; (void)size; abort(); }
bool mesa_cache_db_multipart_entry_write(struct mesa_cache_db_multipart *db, const uint8_t *cache_key_160bit, const void *blob, size_t size) { (void)db; (void)cache_key_160bit; (void)blob; (void)size; abort(); }
void _mesa_blake3_format(char *buf, const unsigned char *blake3) { (void)buf; (void)blake3; abort(); }
uint64_t rand_xorshift128plus(uint64_t *seed) { (void)seed; abort(); }
size_t util_compress_max_compressed_len(size_t in_data_size) { (void)in_data_size; abort(); }
size_t util_compress_deflate(const uint8_t *in_data, size_t in_data_size, uint8_t *out_data, size_t out_buff_size) { (void)in_data; (void)in_data_size; (void)out_data; (void)out_buff_size; abort(); }
bool util_compress_inflate(const uint8_t *in_data, size_t in_data_size, uint8_t *out_data, size_t out_data_size) { (void)in_data; (void)in_data_size; (void)out_data; (void)out_data_size; abort(); }
uint32_t util_hash_crc32(const void *data, size_t size) { (void)data; (void)size; abort(); }

static int checks, failures;

#define CHECK(cond)                                                              \
   do {                                                                          \
      checks++;                                                                  \
      if (!(cond)) {                                                             \
         failures++;                                                             \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
      }                                                                          \
   } while (0)

static const char *fake_darwin_cache_dir;
static size_t fake_darwin_return_override;

static size_t
fake_darwin_user_cache_dir(char *buf, size_t size)
{
   if (fake_darwin_return_override > 0) {
      if (buf && size > 0)
         buf[0] = '\0';
      return fake_darwin_return_override;
   }
   if (!fake_darwin_cache_dir)
      return 0;
   size_t needed = strlen(fake_darwin_cache_dir) + 1;
   if (buf && size >= needed)
      memcpy(buf, fake_darwin_cache_dir, needed);
   return needed;
}

static void
clear_cache_env(void)
{
   unsetenv("MESA_SHADER_CACHE_DISABLE");
   unsetenv("MESA_GLSL_CACHE_DISABLE");
   unsetenv("MESA_GLSL_DISABLE_IO_OPT");
   unsetenv("MESA_SHADER_CACHE_DIR");
   unsetenv("MESA_GLSL_CACHE_DIR");
   unsetenv("XDG_CACHE_HOME");
   unsetenv("HOME");
}

static int
chmod_and_remove_cb(const char *path, const struct stat *sb, int typeflag,
                    struct FTW *ftwbuf)
{
   (void)sb;
   (void)ftwbuf;
   if (typeflag == FTW_DP || typeflag == FTW_D)
      (void)chmod(path, 0700);
   return remove(path);
}

static void
rmrf_dir(const char *path)
{
   (void)nftw(path, chmod_and_remove_cb, 32, FTW_DEPTH | FTW_PHYS);
}

static bool
path_exists_lstat(const char *path)
{
   struct stat sb;
   return lstat(path, &sb) == 0;
}

static bool
dir_is_private_0700(const char *path)
{
   struct stat sb;
   if (lstat(path, &sb) != 0)
      return false;
   return S_ISDIR(sb.st_mode) && sb.st_uid == geteuid() &&
          (sb.st_mode & 0777) == 0700;
}

static void
make_dir_mode(const char *path, mode_t mode)
{
   CHECK(mkdir(path, 0700) == 0);
   CHECK(chmod(path, mode) == 0);
}

static void
run_tests(const char *root)
{
   void *mem_ctx = ralloc_context(NULL);
   char explicit_dir[PATH_MAX], home_ok[PATH_MAX], home_ro[PATH_MAX];
   char home_ro_cache[PATH_MAX], home_ro_cache_sub[PATH_MAX];
   char home_sym_cache[PATH_MAX], home_sym_cache_sub[PATH_MAX];
   char home_bad_leaf[PATH_MAX], home_bad_leaf_cache[PATH_MAX], home_bad_leaf_sub[PATH_MAX];
   char darwin_ok[PATH_MAX], darwin_ok_slash[PATH_MAX];
   char darwin_ro[PATH_MAX], darwin_ww[PATH_MAX], darwin_sym[PATH_MAX];
   char darwin_bad_leaf[PATH_MAX], darwin_bad_leaf_sub[PATH_MAX];
   char darwin_sym_leaf[PATH_MAX], darwin_sym_leaf_sub[PATH_MAX];
   char explicit_ro[PATH_MAX], explicit_ww[PATH_MAX], explicit_sym[PATH_MAX];
   char expected[PATH_MAX], probe[PATH_MAX];

   snprintf(explicit_dir, sizeof(explicit_dir), "%s/explicit", root);
   snprintf(explicit_ro, sizeof(explicit_ro), "%s/explicit_ro", root);
   snprintf(explicit_ww, sizeof(explicit_ww), "%s/explicit_ww", root);
   snprintf(explicit_sym, sizeof(explicit_sym), "%s/explicit_sym", root);
   snprintf(home_ok, sizeof(home_ok), "%s/home_ok", root);
   snprintf(home_ro, sizeof(home_ro), "%s/home_ro", root);
   snprintf(home_ro_cache, sizeof(home_ro_cache), "%s/home_ro_cache", root);
   snprintf(home_ro_cache_sub, sizeof(home_ro_cache_sub), "%s/.cache", home_ro_cache);
   snprintf(home_sym_cache, sizeof(home_sym_cache), "%s/home_sym_cache", root);
   snprintf(home_sym_cache_sub, sizeof(home_sym_cache_sub), "%s/.cache", home_sym_cache);
   snprintf(home_bad_leaf, sizeof(home_bad_leaf), "%s/home_bad_leaf", root);
   snprintf(home_bad_leaf_cache, sizeof(home_bad_leaf_cache), "%s/.cache", home_bad_leaf);
   snprintf(home_bad_leaf_sub, sizeof(home_bad_leaf_sub), "%s/mesa_shader_cache", home_bad_leaf_cache);
   snprintf(darwin_ok, sizeof(darwin_ok), "%s/darwin_ok", root);
   snprintf(darwin_ok_slash, sizeof(darwin_ok_slash), "%s/darwin_ok/", root);
   snprintf(darwin_ro, sizeof(darwin_ro), "%s/darwin_ro", root);
   snprintf(darwin_ww, sizeof(darwin_ww), "%s/darwin_ww", root);
   snprintf(darwin_sym, sizeof(darwin_sym), "%s/darwin_sym", root);
   snprintf(darwin_bad_leaf, sizeof(darwin_bad_leaf), "%s/darwin_bad_leaf", root);
   snprintf(darwin_bad_leaf_sub, sizeof(darwin_bad_leaf_sub), "%s/mesa_shader_cache", darwin_bad_leaf);
   snprintf(darwin_sym_leaf, sizeof(darwin_sym_leaf), "%s/darwin_sym_leaf", root);
   snprintf(darwin_sym_leaf_sub, sizeof(darwin_sym_leaf_sub), "%s/mesa_shader_cache", darwin_sym_leaf);

   make_dir_mode(explicit_dir, 0700);
   make_dir_mode(explicit_ro, 0500);
   make_dir_mode(explicit_ww, 0777);
   CHECK(symlink(explicit_dir, explicit_sym) == 0);

   make_dir_mode(home_ok, 0700);
   make_dir_mode(home_ro, 0500);

   make_dir_mode(home_ro_cache, 0700);
   make_dir_mode(home_ro_cache_sub, 0500);

   make_dir_mode(home_sym_cache, 0700);
   CHECK(symlink(explicit_dir, home_sym_cache_sub) == 0);

   make_dir_mode(home_bad_leaf, 0700);
   make_dir_mode(home_bad_leaf_cache, 0700);
   make_dir_mode(home_bad_leaf_sub, 0777);

   make_dir_mode(darwin_ok, 0700);
   make_dir_mode(darwin_ro, 0500);
   make_dir_mode(darwin_ww, 0777);
   CHECK(symlink(darwin_ok, darwin_sym) == 0);

   make_dir_mode(darwin_bad_leaf, 0700);
   make_dir_mode(darwin_bad_leaf_sub, 0770);

   make_dir_mode(darwin_sym_leaf, 0700);
   CHECK(symlink(explicit_dir, darwin_sym_leaf_sub) == 0);

   disk_cache_darwin_set_user_cache_dir_fn_for_test(fake_darwin_user_cache_dir);

   /* 1. MESA_SHADER_CACHE_DISABLE=true and =1 strictly disable cache. */
   clear_cache_env();
   setenv("MESA_SHADER_CACHE_DIR", explicit_dir, 1);
   setenv("HOME", home_ok, 1);
   fake_darwin_cache_dir = darwin_ok_slash;
   fake_darwin_return_override = 0;

   setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
   CHECK(!disk_cache_enabled());
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   setenv("MESA_SHADER_CACHE_DISABLE", "1", 1);
   CHECK(!disk_cache_enabled());
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   snprintf(probe, sizeof(probe), "%s/mesa_shader_cache", explicit_dir);
   CHECK(!path_exists_lstat(probe));
   snprintf(probe, sizeof(probe), "%s/mesa_shader_cache", darwin_ok);
   CHECK(!path_exists_lstat(probe));

   setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);
   CHECK(disk_cache_enabled());
   unsetenv("MESA_SHADER_CACHE_DISABLE");
   CHECK(disk_cache_enabled());

   /* 2. Precedence: MESA_SHADER_CACHE_DIR wins over writable HOME and Darwin fallback. */
   const char *res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                                   DISK_CACHE_MULTI_FILE, true);
   snprintf(expected, sizeof(expected), "%s/mesa_shader_cache", explicit_dir);
   CHECK(res != NULL && strcmp(res, expected) == 0);
   CHECK(dir_is_private_0700(expected));
   snprintf(probe, sizeof(probe), "%s/.cache", home_ok);
   CHECK(!path_exists_lstat(probe));
   snprintf(probe, sizeof(probe), "%s/mesa_shader_cache", darwin_ok);
   CHECK(!path_exists_lstat(probe));

   /* 3. Explicit MESA_SHADER_CACHE_DIR fails closed on unwritable, symlink, or world-writable dir. */
   setenv("MESA_SHADER_CACHE_DIR", explicit_ro, 1);
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);
   setenv("MESA_SHADER_CACHE_DIR", explicit_sym, 1);
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);
   setenv("MESA_SHADER_CACHE_DIR", explicit_ww, 1);
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);
   setenv("MESA_SHADER_CACHE_DIR", "/tmp", 1);
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);
   snprintf(probe, sizeof(probe), "%s/mesa_shader_cache", darwin_ok);
   CHECK(!path_exists_lstat(probe));

   /* 4. Writable $HOME/.cache wins over Darwin fallback when MESA_SHADER_CACHE_DIR is unset. */
   unsetenv("MESA_SHADER_CACHE_DIR");
   setenv("HOME", home_ok, 1);
   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true);
   snprintf(expected, sizeof(expected), "%s/.cache/mesa_shader_cache", home_ok);
   CHECK(res != NULL && strcmp(res, expected) == 0);
   CHECK(dir_is_private_0700(expected));
   snprintf(probe, sizeof(probe), "%s/mesa_shader_cache", darwin_ok);
   CHECK(!path_exists_lstat(probe));

   /* Unwritable XDG_CACHE_HOME + unwritable HOME falls back to Darwin user cache dir. */
   setenv("XDG_CACHE_HOME", explicit_ro, 1);
   setenv("HOME", home_ro, 1);
   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, false);
   CHECK(res == NULL);
   unsetenv("XDG_CACHE_HOME");

   /* 5. Inaccessible/unwritable/symlinked $HOME/.cache falls back to _CS_DARWIN_USER_CACHE_DIR. */
   setenv("HOME", home_ro, 1);
   /* mkdir=false before creation must fail closed without creating the subdir. */
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, false) == NULL);
   snprintf(probe, sizeof(probe), "%s/mesa_shader_cache", darwin_ok);
   CHECK(!path_exists_lstat(probe));

   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true);
   snprintf(expected, sizeof(expected), "%s/mesa_shader_cache", darwin_ok);
   CHECK(res != NULL && strcmp(res, expected) == 0);
   CHECK(dir_is_private_0700(expected));

   /* mkdir=false succeeds once created. */
   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, false);
   CHECK(res != NULL && strcmp(res, expected) == 0);

   /* Database and custom subdir variants under Darwin fallback. */
   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_DATABASE, true);
   snprintf(expected, sizeof(expected), "%s/mesa_shader_cache_db", darwin_ok);
   CHECK(res != NULL && strcmp(res, expected) == 0);
   CHECK(dir_is_private_0700(expected));

   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv",
                                       "radv_builtin_shaders",
                                       DISK_CACHE_DATABASE, true);
   snprintf(expected, sizeof(expected), "%s/radv_builtin_shaders", darwin_ok);
   CHECK(res != NULL && strcmp(res, expected) == 0);
   CHECK(dir_is_private_0700(expected));

   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_SINGLE_FILE, true);
   snprintf(expected, sizeof(expected), "%s/mesa_shader_cache_sf/drv/RADV", darwin_ok);
   CHECK(res != NULL && strcmp(res, expected) == 0);
   CHECK(dir_is_private_0700(expected));

   /* Read-only pre-existing $HOME/.cache, symlinked $HOME/.cache, and world-writable leaf all fall back. */
   snprintf(expected, sizeof(expected), "%s/mesa_shader_cache", darwin_ok);
   setenv("HOME", home_ro_cache, 1);
   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true);
   CHECK(res != NULL && strcmp(res, expected) == 0);

   setenv("HOME", home_sym_cache, 1);
   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true);
   CHECK(res != NULL && strcmp(res, expected) == 0);

   setenv("HOME", home_bad_leaf, 1);
   res = disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true);
   CHECK(res != NULL && strcmp(res, expected) == 0);

   /* 6. Fail-closed disabled: reject missing/truncated/world-writable/tmp/symlink Darwin fallback. */
   setenv("HOME", home_ro, 1);
   setenv("TMPDIR", "/tmp", 1);

   fake_darwin_cache_dir = NULL;
   fake_darwin_return_override = 0;
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_return_override = PATH_MAX + 64;
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);
   fake_darwin_return_override = 0;

   fake_darwin_cache_dir = "/tmp/";
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = "/private/tmp/";
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = "/var/tmp/";
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = darwin_ww;
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = darwin_sym;
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = darwin_bad_leaf;
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = darwin_sym_leaf;
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = darwin_ro;
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   fake_darwin_cache_dir = "relative/path";
   CHECK(disk_cache_generate_cache_dir(mem_ctx, "RADV", "drv", NULL,
                                       DISK_CACHE_MULTI_FILE, true) == NULL);

   disk_cache_darwin_set_user_cache_dir_fn_for_test(NULL);
   ralloc_free(mem_ctx);
}

int
main(void)
{
   const char *base_tmp = getenv("TMPDIR");
   if (!base_tmp || base_tmp[0] == '\0')
      base_tmp = ".";

   char tmpl[PATH_MAX];
   int n = snprintf(tmpl, sizeof(tmpl), "%s/disk-cache-darwin-test-XXXXXX", base_tmp);
   assert(n > 0 && (size_t)n < sizeof(tmpl));

   char *root = mkdtemp(tmpl);
   assert(root != NULL);

   run_tests(root);
   rmrf_dir(root);

   printf("disk_cache_darwin_test: %d checks, %d failures\n", checks, failures);
   return failures == 0 ? 0 : 1;
}
