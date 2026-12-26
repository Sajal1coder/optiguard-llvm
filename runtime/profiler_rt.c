#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OPTIGUARD_TOP_K 10

typedef struct {
  const char *func_name;
  const char **block_names;
  uint64_t *counters;
  uint64_t num_blocks;
} optiguard_func_record_t;

typedef struct {
  const char *func_name;
  const char *block_name;
  uint64_t count;
} optiguard_block_entry_t;

static optiguard_func_record_t *g_records = NULL;
static size_t g_num_records = 0;
static size_t g_cap_records = 0;
static int g_reported = 0;

void __optiguard_register(const char *func_name, const char **block_names,
                          uint64_t *counters, uint64_t num_blocks) {
  if (!func_name || !block_names || !counters || num_blocks == 0)
    return;

  if (g_num_records == g_cap_records) {
    size_t new_cap = g_cap_records == 0 ? 16 : g_cap_records * 2;
    optiguard_func_record_t *new_buf = (optiguard_func_record_t *)realloc(
        g_records, new_cap * sizeof(optiguard_func_record_t));
    if (!new_buf)
      return;
    g_records = new_buf;
    g_cap_records = new_cap;
  }

  g_records[g_num_records].func_name = func_name;
  g_records[g_num_records].block_names = block_names;
  g_records[g_num_records].counters = counters;
  g_records[g_num_records].num_blocks = num_blocks;
  ++g_num_records;
}

static int compare_entries_desc(const void *a, const void *b) {
  const optiguard_block_entry_t *ea = (const optiguard_block_entry_t *)a;
  const optiguard_block_entry_t *eb = (const optiguard_block_entry_t *)b;
  if (ea->count < eb->count)
    return 1;
  if (ea->count > eb->count)
    return -1;
  return 0;
}

static void write_json_escaped(FILE *out, const char *s) {
  for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
    if (*p == '"' || *p == '\\') {
      fputc('\\', out);
      fputc((int)*p, out);
    } else if (*p == '\n') {
      fputs("\\n", out);
    } else if (*p == '\r') {
      fputs("\\r", out);
    } else if (*p == '\t') {
      fputs("\\t", out);
    } else {
      fputc((int)*p, out);
    }
  }
}

void __optiguard_report(void) {
  if (g_reported)
    return;
  g_reported = 1;

  size_t total_blocks = 0;
  for (size_t i = 0; i < g_num_records; ++i)
    total_blocks += (size_t)g_records[i].num_blocks;

  if (total_blocks == 0) {
    free(g_records);
    g_records = NULL;
    return;
  }

  optiguard_block_entry_t *entries = (optiguard_block_entry_t *)malloc(
      total_blocks * sizeof(optiguard_block_entry_t));
  if (!entries) {
    free(g_records);
    g_records = NULL;
    return;
  }

  size_t idx = 0;
  for (size_t i = 0; i < g_num_records; ++i) {
    const optiguard_func_record_t *rec = &g_records[i];
    for (uint64_t j = 0; j < rec->num_blocks; ++j) {
      entries[idx].func_name = rec->func_name;
      entries[idx].block_name = rec->block_names[j];
      entries[idx].count = rec->counters[j];
      ++idx;
    }
  }

  qsort(entries, total_blocks, sizeof(optiguard_block_entry_t),
        compare_entries_desc);

  const char *out_path = getenv("OPTIGUARD_OUTPUT");
  FILE *out = stderr;
  int should_close = 0;
  if (out_path && out_path[0] != '\0') {
    FILE *fp = fopen(out_path, "w");
    if (fp) {
      out = fp;
      should_close = 1;
    }
  }

  const char *fmt = getenv("OPTIGUARD_FORMAT");
  size_t limit = total_blocks < OPTIGUARD_TOP_K ? total_blocks : OPTIGUARD_TOP_K;

  if (fmt && strcmp(fmt, "json") == 0) {
    fputs("[\n", out);
    for (size_t i = 0; i < limit; ++i) {
      fputs("  {\"function\": \"", out);
      write_json_escaped(out, entries[i].func_name);
      fputs("\", \"block\": \"", out);
      write_json_escaped(out, entries[i].block_name);
      fprintf(out, "\", \"count\": %" PRIu64 "}%s\n", entries[i].count,
              (i + 1 < limit) ? "," : "");
    }
    fputs("]\n", out);
  } else if (fmt && strcmp(fmt, "csv") == 0) {
    fputs("function,block,count\n", out);
    for (size_t i = 0; i < limit; ++i) {
      fprintf(out, "%s,%s,%" PRIu64 "\n", entries[i].func_name,
              entries[i].block_name, entries[i].count);
    }
  } else {
    fputs("=== OptiGuard Top-10 Hot Basic Blocks ===\n", out);
    for (size_t i = 0; i < limit; ++i) {
      fprintf(out, "  #%2zu  %-24s :: %-18s  %" PRIu64 "\n", i + 1,
              entries[i].func_name, entries[i].block_name, entries[i].count);
    }
    fputs("=========================================\n", out);
  }

  if (should_close)
    fclose(out);

  free(entries);
  free(g_records);
  g_records = NULL;
  g_num_records = 0;
  g_cap_records = 0;
}
