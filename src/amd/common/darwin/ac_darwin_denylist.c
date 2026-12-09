/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Pure-C per-process Vulkan denylist policy and bundled-ICD self-delegation
 * for Garnet RADV on Darwin.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ac_darwin_denylist.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#endif

#define ACD_JSON_MAX_DEPTH 16u
#define ACD_MAX_ICD_JSONS  32u

struct json_cursor {
   const char *buf;
   size_t len;
   size_t pos;
   bool err;
};

static void
json_skip_ws(struct json_cursor *c)
{
   while (c->pos < c->len) {
      unsigned char ch = (unsigned char)c->buf[c->pos];
      if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
         c->pos++;
      else
         break;
   }
}

static bool
json_consume(struct json_cursor *c, char expected)
{
   json_skip_ws(c);
   if (c->pos >= c->len || c->buf[c->pos] != expected) {
      c->err = true;
      return false;
   }
   c->pos++;
   return true;
}

static int
hex_val(char ch)
{
   if (ch >= '0' && ch <= '9')
      return ch - '0';
   if (ch >= 'a' && ch <= 'f')
      return 10 + (ch - 'a');
   if (ch >= 'A' && ch <= 'F')
      return 10 + (ch - 'A');
   return -1;
}

static bool
json_parse_string(struct json_cursor *c, char *out, size_t out_cap)
{
   json_skip_ws(c);
   if (c->pos >= c->len || c->buf[c->pos] != '"') {
      c->err = true;
      return false;
   }
   c->pos++; /* skip opening '"' */

   size_t w = 0;
   while (c->pos < c->len) {
      unsigned char ch = (unsigned char)c->buf[c->pos++];
      if (ch == '"') {
         if (out && out_cap > 0)
            out[w] = '\0';
         return true;
      }
      if (ch < 0x20u) {
         c->err = true;
         return false;
      }
      if (ch == '\\') {
         if (c->pos >= c->len) {
            c->err = true;
            return false;
         }
         char esc = c->buf[c->pos++];
         unsigned char decoded = 0;
         switch (esc) {
         case '"':  decoded = '"'; break;
         case '\\': decoded = '\\'; break;
         case '/':  decoded = '/'; break;
         case 'b':  decoded = '\b'; break;
         case 'f':  decoded = '\f'; break;
         case 'n':  decoded = '\n'; break;
         case 'r':  decoded = '\r'; break;
         case 't':  decoded = '\t'; break;
         case 'u': {
            if (c->pos + 4 > c->len) {
               c->err = true;
               return false;
            }
            uint32_t cp = 0;
            for (int i = 0; i < 4; i++) {
               int hv = hex_val(c->buf[c->pos++]);
               if (hv < 0) {
                  c->err = true;
                  return false;
               }
               cp = (cp << 4) | (uint32_t)hv;
            }
            if (cp == 0) {
               /* Reject NUL injection inside strings. */
               c->err = true;
               return false;
            }
            if (cp < 0x80u) {
               decoded = (unsigned char)cp;
            } else if (cp < 0x800u) {
               if (out && w + 2 < out_cap) {
                  out[w++] = (char)(0xC0u | (cp >> 6));
                  out[w++] = (char)(0x80u | (cp & 0x3Fu));
               }
               continue;
            } else {
               if (out && w + 3 < out_cap) {
                  out[w++] = (char)(0xE0u | (cp >> 12));
                  out[w++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                  out[w++] = (char)(0x80u | (cp & 0x3Fu));
               }
               continue;
            }
            break;
         }
         default:
            c->err = true;
            return false;
         }
         if (out && w + 1 < out_cap)
            out[w++] = (char)decoded;
      } else {
         if (out && w + 1 < out_cap)
            out[w++] = (char)ch;
      }
   }

   c->err = true;
   return false;
}

static bool
json_skip_value(struct json_cursor *c, uint32_t depth);

static bool
json_skip_number(struct json_cursor *c)
{
   json_skip_ws(c);
   if (c->pos < c->len && c->buf[c->pos] == '-')
      c->pos++;
   if (c->pos >= c->len) {
      c->err = true;
      return false;
   }
   if (c->buf[c->pos] == '0') {
      c->pos++;
   } else if (c->buf[c->pos] >= '1' && c->buf[c->pos] <= '9') {
      while (c->pos < c->len && isdigit((unsigned char)c->buf[c->pos]))
         c->pos++;
   } else {
      c->err = true;
      return false;
   }
   if (c->pos < c->len && c->buf[c->pos] == '.') {
      c->pos++;
      if (c->pos >= c->len || !isdigit((unsigned char)c->buf[c->pos])) {
         c->err = true;
         return false;
      }
      while (c->pos < c->len && isdigit((unsigned char)c->buf[c->pos]))
         c->pos++;
   }
   if (c->pos < c->len && (c->buf[c->pos] == 'e' || c->buf[c->pos] == 'E')) {
      c->pos++;
      if (c->pos < c->len && (c->buf[c->pos] == '+' || c->buf[c->pos] == '-'))
         c->pos++;
      if (c->pos >= c->len || !isdigit((unsigned char)c->buf[c->pos])) {
         c->err = true;
         return false;
      }
      while (c->pos < c->len && isdigit((unsigned char)c->buf[c->pos]))
         c->pos++;
   }
   return true;
}

static bool
json_match_literal(struct json_cursor *c, const char *lit)
{
   size_t n = strlen(lit);
   if (c->pos + n > c->len || memcmp(c->buf + c->pos, lit, n) != 0) {
      c->err = true;
      return false;
   }
   c->pos += n;
   return true;
}

static bool
json_skip_value(struct json_cursor *c, uint32_t depth)
{
   if (depth > ACD_JSON_MAX_DEPTH) {
      c->err = true;
      return false;
   }
   json_skip_ws(c);
   if (c->pos >= c->len) {
      c->err = true;
      return false;
   }
   char ch = c->buf[c->pos];
   if (ch == '"')
      return json_parse_string(c, NULL, 0);
   if (ch == '{') {
      c->pos++;
      json_skip_ws(c);
      if (c->pos < c->len && c->buf[c->pos] == '}') {
         c->pos++;
         return true;
      }
      for (;;) {
         if (!json_parse_string(c, NULL, 0))
            return false;
         if (!json_consume(c, ':'))
            return false;
         if (!json_skip_value(c, depth + 1))
            return false;
         json_skip_ws(c);
         if (c->pos < c->len && c->buf[c->pos] == ',') {
            c->pos++;
            continue;
         }
         return json_consume(c, '}');
      }
   }
   if (ch == '[') {
      c->pos++;
      json_skip_ws(c);
      if (c->pos < c->len && c->buf[c->pos] == ']') {
         c->pos++;
         return true;
      }
      for (;;) {
         if (!json_skip_value(c, depth + 1))
            return false;
         json_skip_ws(c);
         if (c->pos < c->len && c->buf[c->pos] == ',') {
            c->pos++;
            continue;
         }
         return json_consume(c, ']');
      }
   }
   if (ch == 't')
      return json_match_literal(c, "true");
   if (ch == 'f')
      return json_match_literal(c, "false");
   if (ch == 'n')
      return json_match_literal(c, "null");
   if (ch == '-' || isdigit((unsigned char)ch))
      return json_skip_number(c);

   c->err = true;
   return false;
}

static bool
entry_matches_identity(const char *entry_bundle_id,
                       const char *entry_exec_path,
                       const char *entry_basename,
                       const struct acd_process_identity *id)
{
   if (!id)
      return false;

   bool has_entry_bundle = entry_bundle_id && entry_bundle_id[0] != '\0';
   bool has_entry_exec   = entry_exec_path && entry_exec_path[0] != '\0';
   bool has_entry_base   = entry_basename && entry_basename[0] != '\0';

   bool has_proc_bundle = id->bundle_id[0] != '\0';
   bool has_proc_exec   = id->executable_path[0] != '\0';
   bool has_proc_base   = id->basename[0] != '\0';

   if (has_entry_bundle && has_proc_bundle &&
       strcmp(entry_bundle_id, id->bundle_id) == 0)
      return true;

   if (has_entry_exec && has_proc_exec &&
       strcmp(entry_exec_path, id->executable_path) == 0)
      return true;

   /* Avoid false positive when entry specifies a different bundleId than the running bundle. */
   bool bundle_disagrees = has_entry_bundle && has_proc_bundle &&
                           strcmp(entry_bundle_id, id->bundle_id) != 0;
   if (has_entry_base && has_proc_base && !bundle_disagrees &&
       strcmp(entry_basename, id->basename) == 0)
      return true;

   return false;
}

static bool
parse_denied_object(struct json_cursor *c, const struct acd_process_identity *id, bool *matched)
{
   char bundle_id[256] = { 0 };
   char exec_path[1024] = { 0 };
   char base_name[256] = { 0 };

   if (!json_consume(c, '{'))
      return false;
   json_skip_ws(c);
   if (c->pos < c->len && c->buf[c->pos] == '}') {
      c->pos++;
      return true;
   }

   for (;;) {
      char key[64] = { 0 };
      if (!json_parse_string(c, key, sizeof(key)))
         return false;
      if (!json_consume(c, ':'))
         return false;
      json_skip_ws(c);

      if (strcmp(key, "bundleId") == 0 && c->pos < c->len && c->buf[c->pos] == '"') {
         if (!json_parse_string(c, bundle_id, sizeof(bundle_id)))
            return false;
      } else if (strcmp(key, "executablePath") == 0 && c->pos < c->len && c->buf[c->pos] == '"') {
         if (!json_parse_string(c, exec_path, sizeof(exec_path)))
            return false;
      } else if (strcmp(key, "basename") == 0 && c->pos < c->len && c->buf[c->pos] == '"') {
         if (!json_parse_string(c, base_name, sizeof(base_name)))
            return false;
      } else {
         if (!json_skip_value(c, 2))
            return false;
      }

      json_skip_ws(c);
      if (c->pos < c->len && c->buf[c->pos] == ',') {
         c->pos++;
         continue;
      }
      if (!json_consume(c, '}'))
         return false;
      break;
   }

   if (entry_matches_identity(bundle_id, exec_path, base_name, id))
      *matched = true;
   return true;
}

bool
acd_denylist_json_matches(const char *json, size_t len,
                          const struct acd_process_identity *id,
                          bool *parse_ok)
{
   if (parse_ok)
      *parse_ok = false;
   if (!json || len == 0)
      return false;

   struct json_cursor c = { .buf = json, .len = len, .pos = 0, .err = false };
   bool matched = false;

   if (!json_consume(&c, '{'))
      return false;

   json_skip_ws(&c);
   if (c.pos < c.len && c.buf[c.pos] == '}') {
      c.pos++;
   } else {
      for (;;) {
         char key[64] = { 0 };
         if (!json_parse_string(&c, key, sizeof(key)))
            return false;
         if (!json_consume(&c, ':'))
            return false;
         json_skip_ws(&c);

         if (strcmp(key, "denied") == 0) {
            if (!json_consume(&c, '['))
               return false;
            json_skip_ws(&c);
            if (c.pos < c.len && c.buf[c.pos] == ']') {
               c.pos++;
            } else {
               for (;;) {
                  json_skip_ws(&c);
                  if (c.pos >= c.len) {
                     c.err = true;
                     return false;
                  }
                  if (c.buf[c.pos] == '{') {
                     if (!parse_denied_object(&c, id, &matched))
                        return false;
                  } else if (c.buf[c.pos] == '"') {
                     char sval[1024] = { 0 };
                     if (!json_parse_string(&c, sval, sizeof(sval)))
                        return false;
                     if (id && sval[0] != '\0' &&
                         ((id->bundle_id[0] && strcmp(sval, id->bundle_id) == 0) ||
                          (id->executable_path[0] && strcmp(sval, id->executable_path) == 0) ||
                          (id->basename[0] && strcmp(sval, id->basename) == 0)))
                        matched = true;
                  } else {
                     c.err = true;
                     return false;
                  }
                  json_skip_ws(&c);
                  if (c.pos < c.len && c.buf[c.pos] == ',') {
                     c.pos++;
                     continue;
                  }
                  if (!json_consume(&c, ']'))
                     return false;
                  break;
               }
            }
         } else {
            if (!json_skip_value(&c, 1))
               return false;
         }

         json_skip_ws(&c);
         if (c.pos < c.len && c.buf[c.pos] == ',') {
            c.pos++;
            continue;
         }
         if (!json_consume(&c, '}'))
            return false;
         break;
      }
   }

   json_skip_ws(&c);
   if (c.err || c.pos != c.len)
      return false;

   if (parse_ok)
      *parse_ok = true;
   return matched;
}

static char *
read_bounded_file(const char *path, size_t *out_len)
{
   if (out_len)
      *out_len = 0;
   if (!path || !path[0])
      return NULL;

   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;

   if (fseek(f, 0, SEEK_END) != 0) {
      fclose(f);
      return NULL;
   }
   long sz = ftell(f);
   if (sz <= 0 || (size_t)sz > ACD_DENYLIST_MAX_FILE) {
      fclose(f);
      return NULL;
   }
   if (fseek(f, 0, SEEK_SET) != 0) {
      fclose(f);
      return NULL;
   }

   char *buf = malloc((size_t)sz + 1u);
   if (!buf) {
      fclose(f);
      return NULL;
   }
   size_t got = fread(buf, 1, (size_t)sz, f);
   fclose(f);
   if (got != (size_t)sz) {
      free(buf);
      return NULL;
   }
   buf[got] = '\0';
   if (out_len)
      *out_len = got;
   return buf;
}

bool
acd_denylist_file_matches(const char *path,
                          const struct acd_process_identity *id)
{
   size_t len = 0;
   char *buf = read_bounded_file(path, &len);
   if (!buf)
      return false;

   bool parse_ok = false;
   bool matched = acd_denylist_json_matches(buf, len, id, &parse_ok);
   free(buf);
   return parse_ok && matched;
}

bool
acd_denylist_evaluate(const struct acd_process_identity *id,
                      const char *fallback_env,
                      const char *system_json_path,
                      const char *user_json_path)
{
   if (fallback_env && strcmp(fallback_env, "1") == 0)
      return true;
   if (system_json_path && acd_denylist_file_matches(system_json_path, id))
      return true;
   if (user_json_path && acd_denylist_file_matches(user_json_path, id))
      return true;
   return false;
}

bool
acd_denylist_parse_icd_json_library_path(const char *json, size_t len,
                                         char *out_path, size_t out_cap)
{
   if (out_path && out_cap > 0)
      out_path[0] = '\0';
   if (!json || len == 0 || !out_path || out_cap == 0)
      return false;

   struct json_cursor c = { .buf = json, .len = len, .pos = 0, .err = false };
   bool found = false;

   if (!json_consume(&c, '{'))
      return false;
   json_skip_ws(&c);
   if (c.pos < c.len && c.buf[c.pos] == '}') {
      c.pos++;
   } else {
      for (;;) {
         char key[64] = { 0 };
         if (!json_parse_string(&c, key, sizeof(key)))
            return false;
         if (!json_consume(&c, ':'))
            return false;
         json_skip_ws(&c);

         if (strcmp(key, "ICD") == 0 && c.pos < c.len && c.buf[c.pos] == '{') {
            c.pos++;
            json_skip_ws(&c);
            if (c.pos < c.len && c.buf[c.pos] == '}') {
               c.pos++;
            } else {
               for (;;) {
                  char ikey[64] = { 0 };
                  if (!json_parse_string(&c, ikey, sizeof(ikey)))
                     return false;
                  if (!json_consume(&c, ':'))
                     return false;
                  json_skip_ws(&c);
                  if (strcmp(ikey, "library_path") == 0 && c.pos < c.len && c.buf[c.pos] == '"') {
                     if (!json_parse_string(&c, out_path, out_cap))
                        return false;
                     if (out_path[0] != '\0')
                        found = true;
                  } else {
                     if (!json_skip_value(&c, 2))
                        return false;
                  }
                  json_skip_ws(&c);
                  if (c.pos < c.len && c.buf[c.pos] == ',') {
                     c.pos++;
                     continue;
                  }
                  if (!json_consume(&c, '}'))
                     return false;
                  break;
               }
            }
         } else {
            if (!json_skip_value(&c, 1))
               return false;
         }

         json_skip_ws(&c);
         if (c.pos < c.len && c.buf[c.pos] == ',') {
            c.pos++;
            continue;
         }
         if (!json_consume(&c, '}'))
            return false;
         break;
      }
   }

   json_skip_ws(&c);
   if (c.err || c.pos != c.len || !found) {
      out_path[0] = '\0';
      return false;
   }
   return true;
}

static const char *
path_basename_ptr(const char *path)
{
   if (!path)
      return "";
   const char *slash = strrchr(path, '/');
   return slash ? slash + 1 : path;
}

static bool
is_self_icd_path(const char *candidate, const char *self_path)
{
   if (!candidate || !candidate[0])
      return true;

   const char *base = path_basename_ptr(candidate);
   if (strcmp(base, "libvulkan_radeon.dylib") == 0 ||
       strcmp(base, "libvulkan_radeon.so") == 0)
      return true;

   if (!self_path || !self_path[0])
      return false;

   if (strcmp(candidate, self_path) == 0)
      return true;

   char cand_real[PATH_MAX];
   char self_real[PATH_MAX];
   if (realpath(candidate, cand_real) && realpath(self_path, self_real)) {
      if (strcmp(cand_real, self_real) == 0)
         return true;
   }
   return false;
}

static bool
candidate_usable(const char *candidate, const char *self_path,
                 char *out_path, size_t out_cap)
{
   if (!candidate || !candidate[0])
      return false;
   if (access(candidate, R_OK) != 0)
      return false;

   char resolved[PATH_MAX];
   const char *final_path = realpath(candidate, resolved) ? resolved : candidate;
   if (is_self_icd_path(final_path, self_path))
      return false;

   size_t n = strlen(final_path);
   if (n + 1 > out_cap)
      return false;
   memcpy(out_path, final_path, n + 1);
   return true;
}

static int
cmp_cstr(const void *a, const void *b)
{
   const char *const *sa = (const char *const *)a;
   const char *const *sb = (const char *const *)b;
   return strcmp(*sa, *sb);
}

static bool
has_json_suffix(const char *name)
{
   size_t n = strlen(name);
   return n > 5 && strcmp(name + n - 5, ".json") == 0;
}

bool
acd_denylist_resolve_fallback_icd(const char *bundle_root,
                                  const char *system_fallback_path,
                                  const char *self_path,
                                  char *out_path, size_t out_cap)
{
   if (out_path && out_cap > 0)
      out_path[0] = '\0';
   if (!out_path || out_cap == 0)
      return false;

   /* 1. <bundle_root>/Contents/Resources/vulkan/icd.d JSON manifests -> ICD.library_path */
   if (bundle_root && bundle_root[0]) {
      char icd_dir[PATH_MAX];
      int nw = snprintf(icd_dir, sizeof(icd_dir), "%s/Contents/Resources/vulkan/icd.d", bundle_root);
      if (nw > 0 && (size_t)nw < sizeof(icd_dir)) {
         DIR *dir = opendir(icd_dir);
         if (dir) {
            char *names[ACD_MAX_ICD_JSONS];
            size_t count = 0;
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL && count < ACD_MAX_ICD_JSONS) {
               if (ent->d_name[0] == '.' || !has_json_suffix(ent->d_name))
                  continue;
               char *dup = strdup(ent->d_name);
               if (dup)
                  names[count++] = dup;
            }
            closedir(dir);

            if (count > 1)
               qsort(names, count, sizeof(names[0]), cmp_cstr);

            bool found = false;
            for (size_t i = 0; i < count && !found; i++) {
               char json_path[PATH_MAX];
               int jw = snprintf(json_path, sizeof(json_path), "%s/%s", icd_dir, names[i]);
               if (jw <= 0 || (size_t)jw >= sizeof(json_path))
                  continue;
               size_t jlen = 0;
               char *jbuf = read_bounded_file(json_path, &jlen);
               if (!jbuf)
                  continue;
               char lib_rel[PATH_MAX] = { 0 };
               if (acd_denylist_parse_icd_json_library_path(jbuf, jlen, lib_rel, sizeof(lib_rel))) {
                  char lib_full[PATH_MAX];
                  if (lib_rel[0] == '/') {
                     if (candidate_usable(lib_rel, self_path, out_path, out_cap))
                        found = true;
                  } else {
                     int lw = snprintf(lib_full, sizeof(lib_full), "%s/%s", icd_dir, lib_rel);
                     if (lw > 0 && (size_t)lw < sizeof(lib_full) &&
                         candidate_usable(lib_full, self_path, out_path, out_cap))
                        found = true;
                  }
               }
               free(jbuf);
            }
            for (size_t i = 0; i < count; i++)
               free(names[i]);
            if (found)
               return true;
         }
      }

      /* 2. <bundle_root>/Contents/Frameworks/libMoltenVK.dylib */
      char fw_mvk[PATH_MAX];
      int fw = snprintf(fw_mvk, sizeof(fw_mvk), "%s/Contents/Frameworks/libMoltenVK.dylib", bundle_root);
      if (fw > 0 && (size_t)fw < sizeof(fw_mvk) &&
          candidate_usable(fw_mvk, self_path, out_path, out_cap))
         return true;
   }

   /* 3. /usr/local/lib/libMoltenVK.dylib (or caller-specified fallback) */
   const char *sys_mvk = system_fallback_path ? system_fallback_path : ACD_DENYLIST_SYSTEM_MVK;
   if (sys_mvk[0] && candidate_usable(sys_mvk, self_path, out_path, out_cap))
      return true;

   return false;
}

bool
acd_denylist_load_delegate(const char *icd_path,
                           const void *self_gipa_sym,
                           struct acd_icd_delegate *out)
{
   if (!out)
      return false;
   out->loaded = false;
   out->dl_handle = NULL;
   out->negotiate_version = NULL;
   out->get_instance_proc_addr = NULL;
   out->get_physical_device_proc_addr = NULL;
   out->delegate_path[0] = '\0';

   if (!icd_path || !icd_path[0])
      return false;

   void *h = dlopen(icd_path, RTLD_NOW | RTLD_LOCAL);
   if (!h)
      return false;

   union {
      void *ptr;
      acd_vk_gipa_fn gipa;
      acd_vk_gpdpa_fn gpdpa;
      acd_vk_negotiate_fn neg;
   } sym;

   sym.ptr = dlsym(h, "vk_icdGetInstanceProcAddr");
   if (!sym.ptr)
      sym.ptr = dlsym(h, "vkGetInstanceProcAddr");
   if (!sym.ptr || (self_gipa_sym && sym.ptr == self_gipa_sym)) {
      dlclose(h);
      return false;
   }
   out->get_instance_proc_addr = sym.gipa;

   sym.ptr = dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
   if (!sym.ptr && out->get_instance_proc_addr)
      out->negotiate_version = (acd_vk_negotiate_fn)(void *)out->get_instance_proc_addr(
         NULL, "vk_icdNegotiateLoaderICDInterfaceVersion");
   else
      out->negotiate_version = sym.neg;

   sym.ptr = dlsym(h, "vk_icdGetPhysicalDeviceProcAddr");
   if (!sym.ptr && out->get_instance_proc_addr)
      out->get_physical_device_proc_addr = (acd_vk_gpdpa_fn)(void *)out->get_instance_proc_addr(
         NULL, "vk_icdGetPhysicalDeviceProcAddr");
   else
      out->get_physical_device_proc_addr = sym.gpdpa;

   out->dl_handle = h;
   snprintf(out->delegate_path, sizeof(out->delegate_path), "%s", icd_path);
   out->loaded = true;
   return true;
}

void
acd_denylist_unload_delegate(struct acd_icd_delegate *d)
{
   if (!d)
      return;
   if (d->dl_handle) {
      dlclose(d->dl_handle);
      d->dl_handle = NULL;
   }
   d->loaded = false;
   d->negotiate_version = NULL;
   d->get_instance_proc_addr = NULL;
   d->get_physical_device_proc_addr = NULL;
}

void
acd_denylist_detect_process_identity(struct acd_process_identity *out)
{
   if (!out)
      return;
   memset(out, 0, sizeof(*out));

#ifdef __APPLE__
   CFBundleRef main_bundle = CFBundleGetMainBundle();
   if (main_bundle) {
      CFStringRef bid = CFBundleGetIdentifier(main_bundle);
      if (bid) {
         (void)CFStringGetCString(bid, out->bundle_id, (CFIndex)sizeof(out->bundle_id),
                                  kCFStringEncodingUTF8);
      }
      CFURLRef bundle_url = CFBundleCopyBundleURL(main_bundle);
      if (bundle_url) {
         (void)CFURLGetFileSystemRepresentation(bundle_url, true,
                                                (UInt8 *)out->bundle_root,
                                                (CFIndex)sizeof(out->bundle_root));
         CFRelease(bundle_url);
      }
   }

   uint32_t exe_sz = (uint32_t)sizeof(out->executable_path);
   char raw_exe[PATH_MAX] = { 0 };
   uint32_t raw_sz = (uint32_t)sizeof(raw_exe);
   if (_NSGetExecutablePath(raw_exe, &raw_sz) == 0) {
      char resolved[PATH_MAX];
      if (realpath(raw_exe, resolved))
         snprintf(out->executable_path, sizeof(out->executable_path), "%s", resolved);
      else
         snprintf(out->executable_path, sizeof(out->executable_path), "%s", raw_exe);
   }
   (void)exe_sz;
#else
   char resolved[PATH_MAX];
   ssize_t n = readlink("/proc/self/exe", resolved, sizeof(resolved) - 1);
   if (n > 0) {
      resolved[n] = '\0';
      snprintf(out->executable_path, sizeof(out->executable_path), "%s", resolved);
   }
#endif

   if (out->executable_path[0]) {
      snprintf(out->basename, sizeof(out->basename), "%s",
               path_basename_ptr(out->executable_path));
   }
}

static struct acd_icd_delegate g_process_delegate;
static const void *g_self_gipa_hint = NULL;
static pthread_once_t g_delegate_once = PTHREAD_ONCE_INIT;

static void
init_process_delegate_once(void)
{
   memset(&g_process_delegate, 0, sizeof(g_process_delegate));

   struct acd_process_identity id;
   acd_denylist_detect_process_identity(&id);

   char user_json[PATH_MAX] = { 0 };
   const char *home = getenv("HOME");
   if (home && home[0]) {
      int nw = snprintf(user_json, sizeof(user_json), "%s/%s", home, ACD_DENYLIST_USER_REL);
      if (nw <= 0 || (size_t)nw >= sizeof(user_json))
         user_json[0] = '\0';
   }

   bool denied = acd_denylist_evaluate(&id,
                                       getenv("GARNET_VULKAN_FALLBACK"),
                                       ACD_DENYLIST_SYSTEM_PATH,
                                       user_json[0] ? user_json : NULL);
   g_process_delegate.denylisted = denied;
   if (!denied)
      return;

   char self_path[PATH_MAX] = { 0 };
   Dl_info dli;
   if (dladdr((const void *)&init_process_delegate_once, &dli) && dli.dli_fname)
      snprintf(self_path, sizeof(self_path), "%s", dli.dli_fname);

   char fallback_icd[PATH_MAX] = { 0 };
   if (acd_denylist_resolve_fallback_icd(id.bundle_root,
                                         ACD_DENYLIST_SYSTEM_MVK,
                                         self_path,
                                         fallback_icd,
                                         sizeof(fallback_icd))) {
      const void *self_gipa = __atomic_load_n(&g_self_gipa_hint, __ATOMIC_ACQUIRE);
      (void)acd_denylist_load_delegate(fallback_icd, self_gipa, &g_process_delegate);
   }
}

const struct acd_icd_delegate *
acd_denylist_get_process_delegate(const void *self_gipa_sym)
{
   if (self_gipa_sym) {
      const void *expected = NULL;
      (void)__atomic_compare_exchange_n(&g_self_gipa_hint, &expected, self_gipa_sym,
                                        false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
   }
   pthread_once(&g_delegate_once, init_process_delegate_once);
   return &g_process_delegate;
}
