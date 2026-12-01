/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * irlib.bin reader (tooling/ir/SPEC.md §1): whole file into memory, bounds-checked header /
 * string / record / blob parsing. Lookup trusts the converter's record order (cats ascending,
 * zh brands before ascii brands, per §1) — no re-sorting. The STB display (brand = city,
 * model = operator) flows purely through the stored strings.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pr_internal.h"

static const unsigned char k_magic[8] = { 'P', 'I', 'R', 'L', 'I', 'B', 1, 0 };

#define k_hdr_size   40u   /* magic[8] + 8 LE u32 fields (SPEC §1) */
#define k_rec_size   56u
#define k_max_file   (64u * 1024u * 1024u)

static uint32_t rd32(const unsigned char *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const unsigned char *p)
{
  return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

typedef struct {
  uint32_t lo;    /* first record of the brand group */
  uint32_t count; /* records in the group */
} BrandGroup;

typedef struct {
  uint8_t     cat;
  const char *name;
  uint32_t    lo, hi;   /* record range of this category */
} CatInfo;

static struct {
  unsigned char     *img;      /* the whole file */
  size_t             img_len;
  char              *cstr;     /* strings copied, NUL-terminated */
  uint32_t          *blob_off; /* string blob offsets, one per entry, ascending */
  uint32_t          *cstr_off; /* the matching offsets inside cstr */
  unsigned           str_count;
  const PrRec       *recs;     /* rec_count parsed records */
  unsigned           rec_count;
  const unsigned char *irext_blob;
  size_t             irext_len;
  const unsigned char *flip_blob;
  size_t             flip_len;
  CatInfo            cats[15];
  int                cat_count;
  int                cat_index[15];      /* cat id -> index in cats[], -1 */
  BrandGroup        *brands[15];         /* per cat id, brand_count[cat] entries */
  int                brand_count[15];
} g_img;

static void free_image(void)
{
  free(g_img.img);    g_img.img = NULL;    g_img.img_len = 0;
  free(g_img.cstr);   g_img.cstr = NULL;
  free(g_img.blob_off); g_img.blob_off = NULL;
  free(g_img.cstr_off); g_img.cstr_off = NULL;
  g_img.str_count = 0;
  free((void *)g_img.recs); g_img.recs = NULL; g_img.rec_count = 0;
  g_img.irext_blob = NULL; g_img.irext_len = 0;
  g_img.flip_blob = NULL;  g_img.flip_len = 0;
  g_img.cat_count = 0;
  for (int c = 0; c < 15; c++) {
    free(g_img.brands[c]); g_img.brands[c] = NULL; g_img.brand_count[c] = 0;
    g_img.cat_index[c] = -1;
  }
}

/* Binary search the ascending blob-offset list; refs may point either at an entry's
   u16 length prefix or at the string content just after it (the converter's choice). */
static int str_lookup(uint32_t ref, unsigned *out)
{
  unsigned lo = 0, hi = g_img.str_count;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2u;
    uint32_t off = g_img.blob_off[mid];
    if (ref == off || ref == off + 2u) { *out = mid; return 1; }
    if (off < ref) lo = mid + 1u; else hi = mid;
  }
  return 0;
}

const char *pr_str_at(uint32_t ref)
{
  unsigned idx;
  if (!g_img.cstr) return NULL;
  if (!str_lookup(ref, &idx)) return NULL;
  return g_img.cstr + g_img.cstr_off[idx];
}

unsigned pr_rec_count(void) { return g_img.rec_count; }

const PrRec *pr_rec_at(unsigned i)
{
  if (!g_img.recs || i >= g_img.rec_count) return NULL;
  return &g_img.recs[i];
}

const unsigned char *pr_irext_blob(const PrRec *r)
{
  if (!r || r->kind != 1u || !g_img.irext_blob) return NULL;
  if ((size_t)r->off + r->len > g_img.irext_len) return NULL;
  return g_img.irext_blob + r->off;
}

/* ---- pr_open ---- */

static int fail(char *err, size_t errcap, int code, const char *msg)
{
  free_image();
  if (err && errcap) { snprintf(err, errcap, "%s", msg); }
  return code;
}

int pr_open(const char *path, char *err, size_t errcap)
{
  FILE *f = NULL;
  long size;
  unsigned char *img = NULL;

  if (g_img.img) pr_close();

  f = fopen(path, "rb");
  if (!f) return fail(err, errcap, -ENOENT, "无法打开文件");
  if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < (long)k_hdr_size || size > (long)k_max_file) {
    fclose(f);
    return fail(err, errcap, -EINVAL, "文件长度不合法");
  }
  rewind(f);
  img = malloc((size_t)size);
  if (!img || fread(img, (size_t)size, 1, f) != 1) {
    free(img); fclose(f);
    return fail(err, errcap, -EIO, "读取文件失败");
  }
  fclose(f);
  g_img.img = img;
  g_img.img_len = (size_t)size;

  if (memcmp(img, k_magic, sizeof(k_magic)) != 0)
    return fail(err, errcap, -EINVAL, "magic 不是 PIRLIB v1");
  if (rd32(img + 8) != 1u)
    return fail(err, errcap, -EINVAL, "容器版本不支持");

  uint32_t str_count = rd32(img + 12);
  uint32_t str_len   = rd32(img + 16);
  uint32_t rec_count = rd32(img + 20);
  uint32_t blob_len  = rd32(img + 28);
  uint32_t flip_len  = rd32(img + 32);
  (void)rd32(img + 24); /* cmd_count: stats only */
  if (rd32(img + 36) != 0u)
    return fail(err, errcap, -EINVAL, "reserved 非零");

  if (str_count > (1u << 24) || rec_count > (1u << 22) ||
      blob_len > k_max_file || flip_len > k_max_file)
    return fail(err, errcap, -EINVAL, "计数超限");
  size_t need = (size_t)k_hdr_size + str_len + (size_t)rec_count * k_rec_size + blob_len + flip_len;
  if (need != g_img.img_len)
    return fail(err, errcap, -EINVAL, "容器长度与各段不一致");

  /* strings: lay out entry offsets, copy into a NUL-terminated arena */
  g_img.str_count = str_count;
  g_img.blob_off = malloc(sizeof(uint32_t) * (str_count ? str_count : 1u));
  g_img.cstr_off = malloc(sizeof(uint32_t) * (str_count ? str_count : 1u));
  g_img.cstr = malloc(str_len + str_count + 1u);
  if (!g_img.blob_off || !g_img.cstr_off || !g_img.cstr)
    return fail(err, errcap, -ENOMEM, "内存不足");

  size_t pos = k_hdr_size;
  size_t wp = 0;
  for (uint32_t i = 0; i < str_count; i++) {
    if (pos + 2u > (size_t)k_hdr_size + str_len)
      return fail(err, errcap, -EINVAL, "字符串区越界");
    uint32_t slen = rd16(img + pos);
    if (slen > 0xffffu - 2u || pos + 2u + slen > (size_t)k_hdr_size + str_len)
      return fail(err, errcap, -EINVAL, "字符串长度不合法");   /* len 0 = "" ref, allowed */
    g_img.blob_off[i] = (uint32_t)(pos - k_hdr_size);   /* refs are blob-relative (SPEC §1) */
    g_img.cstr_off[i] = (uint32_t)wp;
    memcpy(g_img.cstr + wp, img + pos + 2u, slen);
    g_img.cstr[wp + slen] = '\0';
    wp += slen + 1u;
    pos += 2u + slen;
  }
  g_img.cstr[wp] = '\0';

  /* records */
  g_img.rec_count = rec_count;
  g_img.recs = calloc(rec_count ? rec_count : 1u, sizeof(PrRec));
  if (!g_img.recs) return fail(err, errcap, -ENOMEM, "内存不足");
  const unsigned char *rp = img + k_hdr_size + str_len;
  for (uint32_t i = 0; i < rec_count; i++) {
    PrRec *r = (PrRec *)&g_img.recs[i];
    r->kind = rp[0]; r->cat = rp[1]; r->sub = rp[2]; r->flags = rp[3];
    r->cat_str  = rd32(rp + 4);  r->brand    = rd32(rp + 8);
    r->brand_en = rd32(rp + 12); r->brand_py = rd32(rp + 16);
    r->model    = rd32(rp + 20); r->city     = rd32(rp + 24);
    r->operator_ = rd32(rp + 28); r->md5     = rd32(rp + 32);
    r->seq      = rd32(rp + 36); r->off      = rd32(rp + 40);
    r->len      = rd32(rp + 44);
    rp += k_rec_size;

    if (r->kind != 1u && r->kind != 2u)
      return fail(err, errcap, -EINVAL, "记录 kind 不合法");
    if (r->cat < 1u || r->cat > 14u)
      return fail(err, errcap, -EINVAL, "记录 category 不合法");
    if ((r->kind == 1u && (r->sub < 1u || r->sub > 2u)) || (r->kind == 2u && r->sub != 0u))
      return fail(err, errcap, -EINVAL, "记录 sub 不合法");
    const uint32_t refs[6] = { r->cat_str, r->brand, r->brand_en, r->brand_py, r->model, r->md5 };
    for (int q = 0; q < 6; q++) {
      unsigned idx;
      if (!str_lookup(refs[q], &idx))
        return fail(err, errcap, -EINVAL, "记录字符串引用越界");
    }
    if (r->kind == 1u) {
      if ((size_t)r->off + r->len > blob_len)
        return fail(err, errcap, -EINVAL, "irext blob 偏移越界");
    } else {
      if ((size_t)r->off + r->len > flip_len)
        return fail(err, errcap, -EINVAL, "flipper blob 偏移越界");
    }
  }

  g_img.irext_blob = rp;  g_img.irext_len = blob_len;
  g_img.flip_blob  = rp + blob_len; g_img.flip_len = flip_len;

  /* categories: distinct ids in record order (the converter sorts them ascending) */
  g_img.cat_count = 0;
  for (unsigned i = 0; i < rec_count; i++) {
    uint8_t cat = g_img.recs[i].cat;
    int found = -1;
    for (int c = 0; c < g_img.cat_count; c++)
      if (g_img.cats[c].cat == cat) { found = c; break; }
    if (found < 0) {
      if (g_img.cat_count >= 14)
        return fail(err, errcap, -EINVAL, "category 数超限");
      found = g_img.cat_count++;
      g_img.cats[found].cat = cat;
      g_img.cats[found].name = pr_str_at(g_img.recs[i].cat_str);
      g_img.cats[found].lo = i;
    }
    g_img.cats[found].hi = i + 1u;
  }
  /* defensive: keep the category list ascending even if the file order slipped */
  for (int a = 0; a < g_img.cat_count; a++)
    for (int b = a + 1; b < g_img.cat_count; b++)
      if (g_img.cats[b].cat < g_img.cats[a].cat) {
        CatInfo t = g_img.cats[a];
        g_img.cats[a] = g_img.cats[b]; g_img.cats[b] = t;
      }
  for (int c = 0; c < 15; c++) g_img.cat_index[c] = -1;
  for (int c = 0; c < g_img.cat_count; c++) g_img.cat_index[g_img.cats[c].cat] = c;

  /* brand groups per category: runs of consecutive records with the same display name
     (the converter already ordered zh brands before ascii brands — trust the order) */
  for (int ci = 0; ci < g_img.cat_count; ci++) {
    uint8_t cat = g_img.cats[ci].cat;
    uint32_t lo = g_img.cats[ci].lo, hi = g_img.cats[ci].hi;
    g_img.brands[cat] = calloc(hi - lo + 1u, sizeof(BrandGroup));
    if (!g_img.brands[cat])
      return fail(err, errcap, -ENOMEM, "内存不足");
    int n = 0;
    uint32_t i = lo;
    while (i < hi) {
      const char *bn = pr_str_at(g_img.recs[i].brand);
      uint32_t j = i + 1u;
      while (j < hi) {
        const char *b2 = pr_str_at(g_img.recs[j].brand);
        if (!bn || !b2 || strcmp(bn, b2) != 0) break;
        j++;
      }
      g_img.brands[cat][n].lo = i;
      g_img.brands[cat][n].count = j - i;
      n++;
      i = j;
    }
    g_img.brand_count[cat] = n;
  }

  if (err && errcap) err[0] = '\0';
  return 0;
}

void pr_close(void) { free_image(); }

/* ---- lookups ---- */

int pr_category_count(void) { return g_img.cat_count; }

int pr_category_id(int i)
{
  if (i < 0 || i >= g_img.cat_count) return -1;
  return g_img.cats[i].cat;
}

const char *pr_category_name(int i)
{
  if (i < 0 || i >= g_img.cat_count || !g_img.cats[i].name) return "";
  return g_img.cats[i].name;
}

static BrandGroup *brand_group(int cat, int b)
{
  if (cat < 1 || cat > 14 || b < 0 || b >= g_img.brand_count[cat]) return NULL;
  return &g_img.brands[cat][b];
}

int pr_brand_count(int cat)
{
  if (cat < 1 || cat > 14) return 0;
  return g_img.brand_count[cat];
}

const char *pr_brand_name(int cat, int i)
{
  BrandGroup *g = brand_group(cat, i);
  if (!g) return "";
  const char *s = pr_str_at(g_img.recs[g->lo].brand);
  return s ? s : "";
}

const char *pr_brand_en(int cat, int i)
{
  BrandGroup *g = brand_group(cat, i);
  if (!g) return "";
  const char *s = pr_str_at(g_img.recs[g->lo].brand_en);
  return s ? s : "";
}

const char *pr_brand_py(int cat, int i)
{
  BrandGroup *g = brand_group(cat, i);
  if (!g) return "";
  const char *s = pr_str_at(g_img.recs[g->lo].brand_py);
  return s ? s : "";
}

const PrRec *pr_find_model(int cat, int b, int m)
{
  BrandGroup *g = brand_group(cat, b);
  if (!g || m < 0 || m >= (int)g->count) return NULL;
  return &g_img.recs[g->lo + (uint32_t)m];
}

int pr_model_count(int cat, int b)
{
  BrandGroup *g = brand_group(cat, b);
  return g ? (int)g->count : 0;
}

const char *pr_model_name(int cat, int b, int m)
{
  const PrRec *r = pr_find_model(cat, b, m);
  if (!r) return "";
  const char *s = pr_str_at(r->model);
  return s ? s : "";
}

int pr_model_kind(int cat, int b, int m)
{
  const PrRec *r = pr_find_model(cat, b, m);
  return r ? (int)r->kind : -1;
}

int pr_model_flags(int cat, int b, int m)
{
  const PrRec *r = pr_find_model(cat, b, m);
  return r ? (int)r->flags : -1;
}

int pr_cmd_count(int cat, int b, int m)
{
  const PrRec *r = pr_find_model(cat, b, m);
  if (!r || r->kind != 2u) return 0;
  if (r->len < 2u) return 0;
  return (int)rd16(g_img.flip_blob + r->off);
}

int pr_cmd_at(int cat, int b, int m, int c, PrCmd *cmd)
{
  const PrRec *r = pr_find_model(cat, b, m);
  if (!r) return -ENOENT;
  if (r->kind != 2u) return -EINVAL;

  const unsigned char *p = g_img.flip_blob + r->off;
  size_t rem = r->len;
  if (rem < 2u) return -EINVAL;
  uint32_t n = rd16(p);
  p += 2u; rem -= 2u;

  for (uint32_t i = 0; i < n; i++) {
    if (rem < 8u) return -EINVAL;
    uint32_t name_ref = rd32(p);
    uint8_t type = p[4], proto = p[5], bits = p[6];
    const unsigned char *body;
    size_t size;
    if (type == 0u) {                 /* parsed */
      if (rem < 16u) return -EINVAL;
      body = p; size = 16u;
    } else if (type == 1u) {          /* raw: 16-byte common header + 12-byte raw extension */
      if (rem < 28u) return -EINVAL;
      uint32_t cnt = rd16(p + 16);
      if (2u * cnt > rem - 28u) return -EINVAL;
      body = p; size = 28u + 2u * cnt;
    } else {
      return -EINVAL;
    }
    const char *name = pr_str_at(name_ref);
    if (!name) return -EINVAL;

    if ((int)i == c) {
      memset(cmd, 0, sizeof(*cmd));
      cmd->name = name;
      cmd->type = type;
      cmd->proto = proto;
      cmd->bits = bits;
      if (type == 0u) {
        cmd->a = rd32(body + 8);
        cmd->c = rd32(body + 12);
      } else {
        cmd->freq = rd32(body + 20);
        cmd->duty = rd16(body + 24);
        cmd->raw_count = rd16(body + 16);
        cmd->raw_bytes = body + 28u;
      }
      return 0;
    }
    p += size; rem -= size;
  }
  return -ENOENT;
}

const char *pr_cmd_name(int cat, int b, int m, int c)
{
  PrCmd cmd;
  if (pr_cmd_at(cat, b, m, c, &cmd) != 0) return "";
  return cmd.name;
}
