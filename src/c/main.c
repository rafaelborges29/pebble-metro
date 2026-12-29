#include <pebble.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "json.h"
#include "localization.h"
#include "favorites.h"

#define MAX_STATIONS 80
#define MAX_LINES 8
#define CACHE_SLOTS 2
#define MENU_ROWS 4
#define MAX_JSON_TOKENS 1024
#define KEY_CACHE 200
#define KEY_LABELS 210

// All source/model/transport storage is fixed. Navigation allocates no objects.
typedef struct { char id[49], name[81]; uint8_t lines; } Station;
typedef struct { char id[49], name[41]; uint8_t stations[80], count; GColor color; } Line;
typedef struct {
  double value, upper;
  uint32_t received, expires;
  uint8_t type, units, order, valid;
} Prediction;
typedef struct { Prediction predictions[3]; int64_t source_at; bool seen, live; } Arrival;
typedef struct { char station[65], direction[65], line[33]; GColor color; } Labels;
typedef struct { Favorite favorite; uint32_t saved_at, serial; Prediction predictions[3]; } DiskArrival;
typedef struct { uint32_t serial; Labels labels; } DiskLabels;
typedef char CacheMustFitPersistence[(sizeof(DiskArrival) <= PERSIST_DATA_MAX_LENGTH) ? 1 : -1];
typedef char LabelsMustFitPersistence[(sizeof(DiskLabels) <= PERSIST_DATA_MAX_LENGTH) ? 1 : -1];

typedef enum { EMPTY, ARRIVALS, FAVORITES, STATIONS, LINES, DIRECTIONS, ACTIONS, REMOVE, NOTICE } View;
typedef struct { View view; uint8_t row; } History;
typedef enum { SOURCE_CONNECTING, SOURCE_CONNECTED, SOURCE_DISCONNECTED } Source;
typedef enum { SEND_NONE, SEND_HELLO, SEND_WATCH, SEND_CATALOG, SEND_ACK, SEND_SETTINGS } SendType;
typedef enum { SETTINGS_READY, SETTINGS_SAVED, SETTINGS_CONFLICT, SETTINGS_INVALID, SETTINGS_STORAGE, SETTINGS_UNKNOWN } SettingsStatus;
static const char *SETTINGS_STATUS[] = { "ready", "saved", "conflict", "invalid", "storage", "unknown" };

static Window *s_window;
static Layer *s_layer;
static Station s_stations[MAX_STATIONS];
static Line s_lines[MAX_LINES];
static uint8_t s_station_count, s_line_count;
static Favorite s_favorites[MAX_FAVORITES], s_settings_draft[MAX_FAVORITES];
static uint32_t s_revision = 1, s_catalog_id, s_snapshot, s_export_at, s_request_id, s_request_hash;
static uint32_t s_export_request;
static uint8_t s_export_part = 4;
static bool s_export_pending;
static SettingsStatus s_request_status, s_export_status;
static Arrival s_arrivals[MAX_FAVORITES];
static DiskArrival s_disk[CACHE_SLOTS];
static DiskLabels s_disk_labels[CACHE_SLOTS];
static bool s_disk_valid[CACHE_SLOTS], s_invalidate_pending[CACHE_SLOTS], s_forget_pending[CACHE_SLOTS];
static uint32_t s_serial, s_last_invalidation_try;
static uint8_t s_selected, s_draft_station, s_draft_line, s_row;
static History s_history[8];
static uint8_t s_history_count;
static View s_view;
static Source s_source = SOURCE_CONNECTING;
static bool s_ready, s_focused = true, s_storage_error, s_cache_error, s_dirty, s_announced, s_messaging_failed;
static bool s_need_hello, s_need_watch, s_need_catalog, s_outbox_busy;
static uint32_t s_last_now, s_attempt, s_last_sync, s_last_write, s_last_hello, s_switches;
static int64_t s_hello_at, s_offset;
static uint32_t s_feed_generation;
static bool s_generation_known;
static char s_session[49], s_error[64], s_outgoing[1024];
static UiKey s_notice, s_error_key;
static uint32_t s_session_counter;
static SendType s_sending;
static uint32_t s_sending_session;
static bool s_ack_pending;
static uint32_t s_ack_id;
static uint8_t s_ack_part;
static uint32_t s_sent_ack_id;
static uint8_t s_sent_ack_part;
// One fixed-capacity startup allocation keeps the SDK's uint16 virtual image
// below 64 KiB; no model/parser allocations occur during navigation or decoding.
static JsonToken *s_tokens;
static char s_batch[5001], s_chunk[2001];
static uint32_t s_batch_id, s_last_id, s_progress;
static uint16_t s_batch_length, s_last_start, s_last_length;
static uint8_t s_next_part, s_total_parts;

static void draw(void);
static void send_next(void);
static void begin_session(void);
static void persist_cache(bool force);
static void notice(UiKey key);

#ifdef PBL_TOUCH
static bool s_touch_ready, s_touch_armed;
static int8_t s_touch_row;
static void touch_cancel(void) { s_touch_armed = false; }
static void touch_set_active(bool active);
#else
static void touch_cancel(void) {}
#endif

// UI only: never translate source labels, protocol values or persisted records.
static const char *error_text(void) {
  return s_error_key ? localization_get(s_error_key) : localization_diagnostic(s_error);
}

static uint32_t now_seconds(void) { time_t now = time(NULL); return now > 0 ? (uint32_t)now : 0; }
static void export_settings(uint32_t request, SettingsStatus status) {
  s_snapshot++; if (!s_snapshot) s_snapshot++;
  s_export_part = 0; s_export_pending = true;
  s_export_request = request; s_export_status = status;
}
static void favorites_changed(void) {
  s_revision++; if (!s_revision) s_revision++;
  export_settings(s_request_id, s_request_status);
}
static int favorite_count(void) {
  int count = 0;
  for (int i = 0; i < MAX_FAVORITES; i++) if (s_favorites[i].version) count++;
  return count;
}
static int favorite_at(int ordinal) {
  for (int i = 0; i < MAX_FAVORITES; i++) if (s_favorites[i].version && ordinal-- == 0) return i;
  return -1;
}
static int favorite_ordinal(void) {
  int ordinal = 0;
  for (int i = 0; i < s_selected; i++) if (s_favorites[i].version) ordinal++;
  return ordinal;
}
static int station_index(const char *id) {
  for (int i = 0; i < s_station_count; i++) if (!strcmp(s_stations[i].id, id)) return i;
  return -1;
}
static int line_index(const char *id) {
  for (int i = 0; i < s_line_count; i++) if (!strcmp(s_lines[i].id, id)) return i;
  return -1;
}
static bool line_has_station(int line, int station) {
  if (line < 0 || station < 0) return false;
  for (int i = 0; i < s_lines[line].count; i++) if (s_lines[line].stations[i] == station) return true;
  return false;
}
static bool favorite_in_network(const Favorite *f) {
  int station = station_index(f->station), line = line_index(f->line), direction = station_index(f->direction);
  if (!line_has_station(line, station) || direction < 0 || direction == station) return false;
  return direction == s_lines[line].stations[0] || direction == s_lines[line].stations[s_lines[line].count - 1];
}
static void copy_label(char *out, size_t size, const char *source) {
  size_t used = 0;
  while (*source) {
    unsigned char c = (unsigned char)*source;
    size_t bytes = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c < 0xf0 && c >= 0xe0 ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
    if (!bytes || used + bytes >= size) break;
    bool valid = true;
    for (size_t i = 1; i < bytes; i++) if (!source[i] || ((unsigned char)source[i] & 0xc0) != 0x80) valid = false;
    if (!valid) break;
    memcpy(out + used, source, bytes); used += bytes; source += bytes;
  }
  out[used] = 0;
}
static Labels labels_for(const Favorite *f) {
  Labels result = { .color = GColorBlack };
  copy_label(result.station, sizeof(result.station), f->station);
  copy_label(result.direction, sizeof(result.direction), f->direction);
  copy_label(result.line, sizeof(result.line), f->line);
  for (int i = 0; i < CACHE_SLOTS; i++) if (s_disk_valid[i] && favorite_equal(f, &s_disk[i].favorite)) result = s_disk_labels[i].labels;
  int station = station_index(f->station), line = line_index(f->line), direction = station_index(f->direction);
  if (station >= 0) copy_label(result.station, sizeof(result.station), s_stations[station].name);
  if (direction >= 0) copy_label(result.direction, sizeof(result.direction), s_stations[direction].name);
  if (line >= 0) { copy_label(result.line, sizeof(result.line), s_lines[line].name); result.color = s_lines[line].color; }
  return result;
}
static bool prediction_valid(const Prediction *p, uint32_t now) {
  if (p->valid != 1 || !p->type || !p->units || !strchr("etlmi", p->type) || !strchr("sm", p->units) || p->order < 1 || p->order > 3 || !isfinite(p->value) || p->value < 0
    || p->received > now || p->expires <= now || p->expires <= p->received || p->expires - p->received > 120) return false;
  double max = p->units == 'm' ? 1440 : 86400;
  if (p->type == 't') return p->units == 's' && p->value <= now + 86400.0;
  return p->value <= max && (p->type != 'i' || (isfinite(p->upper) && p->upper >= p->value && p->upper <= max));
}
static bool has_predictions(const Arrival *arrival, uint32_t now) {
  for (int i = 0; i < 3; i++) if (prediction_valid(&arrival->predictions[i], now)) return true;
  return false;
}
static void log_memory(const char *reason) {
  APP_LOG(APP_LOG_LEVEL_INFO, "Metro memory %s: used=%lu free=%lu", reason, (unsigned long)heap_bytes_used(), (unsigned long)heap_bytes_free());
}
static void invalidate_disk(const Favorite *favorite, bool keep_labels) {
  for (int i = 0; i < CACHE_SLOTS; i++) if (s_disk_valid[i] && (!favorite || favorite_equal(favorite, &s_disk[i].favorite))) {
    bool stored_eta = false;
    for (int p = 0; p < 3; p++) if (s_disk[i].predictions[p].valid) stored_eta = true;
    if (keep_labels && !stored_eta && !s_invalidate_pending[i]) continue;
    if (!keep_labels) s_forget_pending[i] = true;
    int result = persist_delete(KEY_CACHE + i);
    if (result < 0 && result != E_DOES_NOT_EXIST) { s_cache_error = true; s_invalidate_pending[i] = true; continue; }
    s_invalidate_pending[i] = false;
    if (keep_labels && !s_forget_pending[i]) {
      // Retain route names, never the invalidated estimate. Delete-first stays fail-closed.
      memset(s_disk[i].predictions, 0, sizeof(s_disk[i].predictions)); s_disk[i].saved_at = now_seconds();
      if (persist_write_data(KEY_CACHE + i, &s_disk[i], sizeof(DiskArrival)) != (int)sizeof(DiskArrival)) s_cache_error = true;
    } else { persist_delete(KEY_LABELS + i); s_disk_valid[i] = false; }
    s_forget_pending[i] = false;
  }
}
static void retry_invalidations(void) {
  for (int i = 0; i < CACHE_SLOTS; i++) if (s_invalidate_pending[i]) {
    Favorite favorite = s_disk[i].favorite;
    invalidate_disk(&favorite, !s_forget_pending[i]);
  }
}
static void invalidate_arrivals(void) {
  memset(s_arrivals, 0, sizeof(s_arrivals));
  invalidate_disk(NULL, true); s_dirty = false;
}
static void load_preferences(void) {
  if (!favorites_load(s_favorites)) s_storage_error = true;
  int selected = persist_read_int(KEY_SELECTED);
  s_selected = selected >= 0 && selected < MAX_FAVORITES && s_favorites[selected].version ? selected : 0;
  if (!s_favorites[s_selected].version && favorite_count()) s_selected = favorite_at(0);
  uint32_t now = now_seconds();
  for (int i = 0; i < CACHE_SLOTS; i++) {
    if (persist_get_size(KEY_CACHE + i) != (int)sizeof(DiskArrival) || persist_get_size(KEY_LABELS + i) != (int)sizeof(DiskLabels)
      || persist_read_data(KEY_CACHE + i, &s_disk[i], sizeof(DiskArrival)) != (int)sizeof(DiskArrival)
      || persist_read_data(KEY_LABELS + i, &s_disk_labels[i], sizeof(DiskLabels)) != (int)sizeof(DiskLabels)
      || !favorite_valid(&s_disk[i].favorite) || s_disk_labels[i].serial != s_disk[i].serial) continue;
    Labels *labels = &s_disk_labels[i].labels;
    if (!memchr(labels->station, 0, sizeof(labels->station)) || !memchr(labels->direction, 0, sizeof(labels->direction)) || !memchr(labels->line, 0, sizeof(labels->line))) continue;
    s_disk_valid[i] = true;
    if (s_disk[i].serial > s_serial) s_serial = s_disk[i].serial;
    if (s_disk[i].saved_at > now) continue;
    for (int f = 0; f < MAX_FAVORITES; f++) if (s_favorites[f].version && favorite_equal(&s_favorites[f], &s_disk[i].favorite)) {
      for (int p = 0; p < 3; p++) if (s_disk[i].predictions[p].order == p + 1 && prediction_valid(&s_disk[i].predictions[p], now)) {
        s_arrivals[f].predictions[p] = s_disk[i].predictions[p]; s_arrivals[f].seen = true;
      }
    }
  }
}
static void persist_cache(bool force) {
  uint32_t now = now_seconds();
  if (force || now != s_last_invalidation_try) { s_last_invalidation_try = now; retry_invalidations(); }
  if (!s_dirty || (!force && now - s_last_write < 15)) return;
  s_last_write = now;
  if (!s_favorites[s_selected].version || !has_predictions(&s_arrivals[s_selected], now)) { s_dirty = false; return; }
  int slot = -1;
  for (int i = 0; i < CACHE_SLOTS; i++) if (s_disk_valid[i] && favorite_equal(&s_disk[i].favorite, &s_favorites[s_selected])) slot = i;
  if (slot < 0) for (int i = 0; i < CACHE_SLOTS; i++) if (!s_disk_valid[i]) { slot = i; break; }
  if (slot < 0) slot = s_disk[0].serial <= s_disk[1].serial ? 0 : 1;
  DiskArrival record = { .favorite = s_favorites[s_selected], .saved_at = now, .serial = ++s_serial };
  memcpy(record.predictions, s_arrivals[s_selected].predictions, sizeof(record.predictions));
  DiskLabels labels = { .serial = record.serial, .labels = labels_for(&s_favorites[s_selected]) };
  // Delete the commit record first. A torn write cannot pair new labels with old ETAs.
  int removed = persist_delete(KEY_CACHE + slot);
  if (removed < 0 && removed != E_DOES_NOT_EXIST) { s_cache_error = true; return; }
  s_disk_valid[slot] = false; // The old commit is gone; failed deletion above keeps its tracking.
  s_invalidate_pending[slot] = false; s_forget_pending[slot] = false;
  if (persist_write_data(KEY_LABELS + slot, &labels, sizeof(labels)) != (int)sizeof(labels)) { s_cache_error = true; return; }
  s_disk[slot] = record; s_disk_labels[slot] = labels; s_disk_valid[slot] = true;
  // Keep tracking even an uncertain commit write so later invalidation deletes it.
  if (persist_write_data(KEY_CACHE + slot, &record, sizeof(record)) != (int)sizeof(record)) { s_cache_error = true; return; }
  s_dirty = false; s_cache_error = false;
}
static void save_selection(void) {
  if (persist_write_int(KEY_SELECTED, s_selected) < 0) s_storage_error = true;
}
static int array_at(const JsonDoc *doc, int array, int index) {
  if (array < 0 || doc->tokens[array].type != JSON_ARRAY || index < 0 || index >= doc->tokens[array].size) return -1;
  int token = array + 1;
  while (index--) token = doc->tokens[token].next;
  return token;
}
static bool integer(const JsonDoc *doc, int token, double min, double max, double *result) {
  double value;
  if (!json_number(doc, token, &value) || value < min || value > max || floor(value) != value) return false;
  if (result) *result = value;
  return true;
}
static bool read_id(const JsonDoc *doc, int token, char *out) { return json_string(doc, token, out, 49) && favorite_id_valid(out, 49); }
static int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
static bool receive_catalog(const JsonDoc *doc) {
  int stations = json_get(doc, 0, "stations"), lines = json_get(doc, 0, "lines");
  if (stations < 0 || lines < 0 || doc->tokens[stations].type != JSON_ARRAY || doc->tokens[lines].type != JSON_ARRAY) return false;
  int ns = doc->tokens[stations].size, nl = doc->tokens[lines].size;
  bool cached;
  double catalog_id;
  if (!json_bool(doc, json_get(doc, 0, "cached"), &cached)
    || !integer(doc, json_get(doc, 0, "catalogId"), 1, UINT32_MAX, &catalog_id)) return false;
  if (ns < 1 || ns > MAX_STATIONS || nl < 1 || nl > MAX_LINES) return false;
  bool changed = ns != s_station_count || nl != s_line_count;
  uint8_t masks[MAX_STATIONS] = {0};
  bool served[MAX_LINES][MAX_STATIONS] = {{false}};
  char id[49], other[49], name[241], color[8];
  double value;
  for (int i = 0; i < ns; i++) {
    int station = array_at(doc, stations, i);
    if (doc->tokens[station].type != JSON_ARRAY || doc->tokens[station].size != 3 || !read_id(doc, array_at(doc, station, 0), id)
      || !json_string(doc, array_at(doc, station, 1), name, sizeof(name)) || !name[0]
      || !integer(doc, array_at(doc, station, 2), 1, (1u << nl) - 1, &value)) return false;
    masks[i] = value;
    for (int j = 0; j < i; j++) { read_id(doc, array_at(doc, array_at(doc, stations, j), 0), other); if (!strcmp(id, other)) return false; }
  }
  for (int i = 0; i < nl; i++) {
    int line = array_at(doc, lines, i), path = array_at(doc, line, 3);
    if (doc->tokens[line].type != JSON_ARRAY || doc->tokens[line].size != 4 || !read_id(doc, array_at(doc, line, 0), id)
      || !json_string(doc, array_at(doc, line, 1), name, 121) || !name[0]
      || !json_string(doc, array_at(doc, line, 2), color, sizeof(color)) || strlen(color) != 7 || color[0] != '#'
      || path < 0 || doc->tokens[path].type != JSON_ARRAY || doc->tokens[path].size < 2 || doc->tokens[path].size > MAX_STATIONS) return false;
    for (int c = 1; c < 7; c++) if (hex_digit(color[c]) < 0) return false;
    for (int j = 0; j < i; j++) { read_id(doc, array_at(doc, array_at(doc, lines, j), 0), other); if (!strcmp(id, other)) return false; }
    for (int p = 0; p < doc->tokens[path].size; p++) {
      if (!integer(doc, array_at(doc, path, p), 0, ns - 1, &value) || served[i][(int)value] || !(masks[(int)value] & (1u << i))) return false;
      served[i][(int)value] = true;
    }
  }
  for (int i = 0; i < ns; i++) for (int l = 0; l < nl; l++) if (!!(masks[i] & (1u << l)) != served[l][i]) return false;
  // Only replace the catalogue after the complete message validates.
  touch_cancel(); // A held contact must not select from a replacement catalogue.
  for (int i = 0; i < ns; i++) {
    int station = array_at(doc, stations, i);
    read_id(doc, array_at(doc, station, 0), id);
    if (strcmp(id, s_stations[i].id) || masks[i] != s_stations[i].lines) changed = true;
    memcpy(s_stations[i].id, id, strlen(id) + 1);
    json_string(doc, array_at(doc, station, 1), name, sizeof(name)); copy_label(s_stations[i].name, sizeof(s_stations[i].name), name);
    s_stations[i].lines = masks[i];
  }
  for (int i = 0; i < nl; i++) {
    int line = array_at(doc, lines, i), path = array_at(doc, line, 3);
    read_id(doc, array_at(doc, line, 0), id);
    if (strcmp(id, s_lines[i].id) || s_lines[i].count != doc->tokens[path].size) changed = true;
    memcpy(s_lines[i].id, id, strlen(id) + 1);
    json_string(doc, array_at(doc, line, 1), name, sizeof(name)); copy_label(s_lines[i].name, sizeof(s_lines[i].name), name);
    json_string(doc, array_at(doc, line, 2), color, sizeof(color));
    uint32_t rgb = 0;
    for (int c = 1; c < 7; c++) rgb = (rgb << 4) | hex_digit(color[c]);
    s_lines[i].color = GColorFromRGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
    s_lines[i].count = doc->tokens[path].size;
    for (int p = 0; p < s_lines[i].count; p++) {
      integer(doc, array_at(doc, path, p), 0, ns - 1, &value);
      if (s_lines[i].stations[p] != (int)value) changed = true;
      s_lines[i].stations[p] = value;
    }
  }
  s_station_count = ns; s_line_count = nl; s_error[0] = 0; s_error_key = UI_NONE;
  if (!cached) for (int i = 0; i < MAX_FAVORITES; i++) if (s_favorites[i].version && !favorite_in_network(&s_favorites[i])) {
    memset(&s_arrivals[i], 0, sizeof(Arrival)); invalidate_disk(&s_favorites[i], true);
  }
  bool editing = s_view == STATIONS || s_view == LINES || s_view == DIRECTIONS;
  for (int i = 0; i < s_history_count; i++) if (s_history[i].view == STATIONS || s_history[i].view == LINES || s_history[i].view == DIRECTIONS) editing = true;
  if (changed && editing) {
    s_draft_station = MAX_STATIONS; s_draft_line = MAX_LINES;
    s_history_count = 0; s_row = 0; s_view = favorite_count() ? FAVORITES : EMPTY;
    notice(UI_NOTICE_CATALOG_UPDATED);
  }
  s_catalog_id = (uint32_t)catalog_id;
  export_settings(s_request_id, s_request_status);
  s_need_watch = true;
  log_memory("catalog");
  return true;
}
static bool read_prediction(const JsonDoc *doc, int token, Prediction *p, uint32_t now) {
  char type[2], units[2];
  double order, value, received, expires, upper = 0;
  if (token < 0 || doc->tokens[token].type != JSON_OBJECT || !json_string(doc, json_get(doc, token, "type"), type, sizeof(type)) || !type[0] || !strchr("etlmi", type[0])
    || !json_string(doc, json_get(doc, token, "units"), units, sizeof(units)) || !units[0] || !strchr("sm", units[0])
    || !integer(doc, json_get(doc, token, "order"), 1, 3, &order)
    || !json_number(doc, json_get(doc, token, "value"), &value) || value < 0
    || !json_number(doc, json_get(doc, token, "received"), &received)
    || !json_number(doc, json_get(doc, token, "expires"), &expires)
    || received < 0 || received > 1e15 || expires <= received || expires - received > 120000) return false;
  double mapped = received + s_offset, end = expires + s_offset;
  if (mapped < 0 || mapped > (now + 1.0) * 1000 || end < 0 || end > (now + 121.0) * 1000) return false;
  // Whole seconds avoid the SDK clock's sub-second wobble; validity only shortens.
  uint32_t start = (uint32_t)floor(fmin(mapped, now * 1000.0) / 1000);
  end -= mapped - start * 1000.0;
  if (end <= now * 1000.0) return false;
  if (type[0] == 't') value += s_offset / 1000.0;
  if (type[0] == 'i' && !json_number(doc, json_get(doc, token, "upper"), &upper)) return false;
  *p = (Prediction){ .value = value, .upper = upper, .received = start, .expires = (uint32_t)floor(end / 1000), .type = type[0], .units = units[0], .order = order, .valid = true };
  return prediction_valid(p, now);
}
static bool receive_arrivals(const JsonDoc *doc) {
  char station[49]; double at;
  int list = json_get(doc, 0, "predictions");
  uint32_t now = now_seconds();
  if (!read_id(doc, json_get(doc, 0, "station"), station) || !json_number(doc, json_get(doc, 0, "at"), &at)
    || at < 0 || at > 1e15 || at + s_offset > (now + 1.0) * 1000 || at + s_offset < (now * 1000.0) - 120000
    || list < 0 || doc->tokens[list].type != JSON_ARRAY || doc->tokens[list].size > 64) return false;
  for (int f = 0; f < MAX_FAVORITES; f++) if (s_favorites[f].version && !strcmp(s_favorites[f].station, station) && at >= s_arrivals[f].source_at) {
    Arrival arrival = { .source_at = (int64_t)at, .seen = true, .live = true };
    for (int i = 0; i < doc->tokens[list].size; i++) {
      int token = array_at(doc, list, i);
      if (!json_equal(doc, json_get(doc, token, "direction"), s_favorites[f].direction)) continue;
      Prediction p;
      if (read_prediction(doc, token, &p, now)) arrival.predictions[p.order - 1] = p;
    }
    s_arrivals[f] = arrival;
    if (!has_predictions(&arrival, now)) invalidate_disk(&s_favorites[f], true);
    else if (f == s_selected) s_dirty = true;
  }
  persist_cache(false);
  return true;
}
static bool observe_generation(const JsonDoc *doc) {
  double generation;
  if (!integer(doc, json_get(doc, 0, "generation"), 0, UINT32_MAX, &generation)) return false;
  if ((!s_generation_known && generation != 0) || (s_generation_known && s_feed_generation != (uint32_t)generation)) invalidate_arrivals();
  s_feed_generation = generation; s_generation_known = true;
  return true;
}
static bool read_favorite(const JsonDoc *doc, int token, Favorite *favorite) {
  memset(favorite, 0, sizeof(*favorite)); favorite->version = FORMAT;
  return token >= 0 && doc->tokens[token].type == JSON_ARRAY && doc->tokens[token].size == 3
    && read_id(doc, array_at(doc, token, 0), favorite->station)
    && read_id(doc, array_at(doc, token, 1), favorite->line)
    && read_id(doc, array_at(doc, token, 2), favorite->direction);
}
static bool receive_settings(const JsonDoc *doc, const char *text, size_t length) {
  double request, revision, catalog;
  if (!integer(doc, json_get(doc, 0, "request"), 1, UINT32_MAX, &request)) return false;
  uint32_t fingerprint = 2166136261u;
  for (size_t i = 0; i < length; i++) fingerprint = (fingerprint ^ (uint8_t)text[i]) * 16777619u;
  if ((uint32_t)request <= s_request_id) {
    export_settings((uint32_t)request, (uint32_t)request == s_request_id && fingerprint == s_request_hash ? s_request_status : SETTINGS_INVALID);
    return true;
  }
  s_request_id = (uint32_t)request; s_request_hash = fingerprint; s_request_status = SETTINGS_INVALID;
  int list = json_get(doc, 0, "favorites");
  if (!integer(doc, json_get(doc, 0, "revision"), 1, UINT32_MAX, &revision)
    || !integer(doc, json_get(doc, 0, "catalog"), 1, UINT32_MAX, &catalog)
    || list < 0 || doc->tokens[list].type != JSON_ARRAY || doc->tokens[list].size > MAX_FAVORITES) goto result;
  if ((uint32_t)revision != s_revision || (uint32_t)catalog != s_catalog_id) { s_request_status = SETTINGS_CONFLICT; goto result; }
  bool retained[MAX_FAVORITES] = {false};
  for (int i = 0; i < doc->tokens[list].size; i++) {
    Favorite favorite, previous; bool existing = false;
    if (!read_favorite(doc, array_at(doc, list, i), &favorite)) goto result;
    for (int j = 0; j < i; j++) {
      read_favorite(doc, array_at(doc, list, j), &previous);
      if (favorite_equal(&favorite, &previous)) goto result;
    }
    for (int j = 0; j < MAX_FAVORITES; j++) if (s_favorites[j].version && favorite_equal(&favorite, &s_favorites[j])) { existing = true; retained[j] = true; }
    if (!existing && !favorite_in_network(&favorite)) goto result;
  }
  memset(s_settings_draft, 0, sizeof(s_settings_draft));
  for (int i = 0; i < MAX_FAVORITES; i++) if (retained[i]) s_settings_draft[i] = s_favorites[i];
  for (int i = 0; i < doc->tokens[list].size; i++) {
    Favorite favorite; bool existing = false;
    read_favorite(doc, array_at(doc, list, i), &favorite);
    for (int j = 0; j < MAX_FAVORITES; j++) if (s_settings_draft[j].version && favorite_equal(&favorite, &s_settings_draft[j])) existing = true;
    if (!existing) for (int j = 0; j < MAX_FAVORITES; j++) if (!s_settings_draft[j].version) { s_settings_draft[j] = favorite; break; }
  }
  FavoriteSave saved = favorites_save(s_settings_draft);
  if (saved != FAVORITES_SAVED) { s_storage_error = true; s_request_status = saved == FAVORITES_UNKNOWN ? SETTINGS_UNKNOWN : SETTINGS_STORAGE; goto result; }
  for (int i = 0; i < MAX_FAVORITES; i++) if (!retained[i]) {
    if (s_favorites[i].version) invalidate_disk(&s_favorites[i], false);
    memset(&s_arrivals[i], 0, sizeof(Arrival));
  }
  bool selected_retained = retained[s_selected];
  memcpy(s_favorites, s_settings_draft, sizeof(s_favorites));
  if (!selected_retained) {
    s_selected = favorite_count() ? favorite_at(0) : 0;
    s_arrivals[s_selected].live = false; s_dirty = false;
  }
  s_storage_error = false; save_selection(); s_need_watch = true; favorites_changed();
  s_request_status = SETTINGS_SAVED;
  // Phone edits are quiet. Keep the user's watch screen/draft unless its selected
  // route disappeared, in which case an action/removal screen would target a new route.
  if (s_view == EMPTY || (!selected_retained && (s_view == ARRIVALS || s_view == ACTIONS || s_view == REMOVE || s_view == NOTICE))) {
    s_history_count = 0; s_row = 0; s_view = favorite_count() ? ARRIVALS : EMPTY;
  }
  if (s_view == FAVORITES && s_row >= favorite_count() + 2) s_row = 0;
  for (int i = 0; i < s_history_count; i++) {
    if (s_history[i].view == EMPTY && favorite_count()) s_history[i] = (History){ .view = FAVORITES };
    if (s_history[i].view == ARRIVALS && !favorite_count()) s_history[i] = (History){ .view = EMPTY };
  }
result:
  export_settings(s_request_id, s_request_status);
  touch_cancel();
  return true;
}
static bool logical_message(const char *text, size_t length) {
  JsonDoc doc;
  if (!json_parse(&doc, text, length, s_tokens, MAX_JSON_TOKENS) || doc.tokens[0].type != JSON_OBJECT) return false;
  int type = json_get(&doc, 0, "type");
  if (s_ready && (json_equal(&doc, type, "connection") || json_equal(&doc, type, "arrivals")) && !observe_generation(&doc)) return false;
  if (json_equal(&doc, type, "hello")) {
    double echo, at;
    if (!json_number(&doc, json_get(&doc, 0, "echo"), &echo) || echo != s_hello_at || !json_number(&doc, json_get(&doc, 0, "at"), &at) || at < 0 || at > 1e15) return false;
    s_offset = s_hello_at - (int64_t)at; s_ready = true; s_need_watch = true;
    if (!s_station_count) s_need_catalog = true;
  } else if (!s_ready) return false;
  else if (json_equal(&doc, type, "settings-get")) {
    export_settings(s_request_id, s_request_status);
  } else if (json_equal(&doc, type, "settings-receipt")) {
    double snapshot, part;
    if (!integer(&doc, json_get(&doc, 0, "snapshot"), 1, UINT32_MAX, &snapshot)
      || !integer(&doc, json_get(&doc, 0, "part"), 0, 3, &part)) return false;
    if ((uint32_t)snapshot == s_snapshot && (int)part == s_export_part) {
      s_export_part++; s_export_pending = s_export_part < 4;
    }
  } else if (json_equal(&doc, type, "settings-save")) {
    if (!receive_settings(&doc, text, length)) return false;
  } else if (json_equal(&doc, type, "catalog")) {
    if (!receive_catalog(&doc)) { s_error_key = UI_ERROR_INVALID_STATION_DATA; return false; }
  } else if (json_equal(&doc, type, "arrivals")) {
    if (!receive_arrivals(&doc)) return false;
  } else if (json_equal(&doc, type, "connection")) {
    int status = json_get(&doc, 0, "status");
    if (json_equal(&doc, status, "connected")) s_source = SOURCE_CONNECTED;
    else if (json_equal(&doc, status, "connecting")) s_source = SOURCE_CONNECTING;
    else if (json_equal(&doc, status, "disconnected")) { s_source = SOURCE_DISCONNECTED; invalidate_arrivals(); }
    else return false;
    s_error_key = UI_NONE;
    char error[128];
    if (json_string(&doc, json_get(&doc, 0, "error"), error, sizeof(error))) copy_label(s_error, sizeof(s_error), error);
    else s_error[0] = 0;
  }
  draw(); return true;
}
static void receive_packet(DictionaryIterator *iterator, void *context) {
  (void)context;
  Tuple *tuple = dict_find(iterator, MESSAGE_KEY_DATA);
  if (!tuple || tuple->type != TUPLE_CSTRING || tuple->length < 2 || tuple->length > 4096) return;
  const char *raw = (const char *)tuple->value;
  if (raw[tuple->length - 1] != 0 || memchr(raw, 0, tuple->length - 1)) return;
  JsonDoc doc;
  double v, id, part, total;
  if (!json_parse(&doc, raw, tuple->length - 1, s_tokens, MAX_JSON_TOKENS)) return;
  if (s_tokens[0].type == JSON_OBJECT && !s_tokens[0].size) { // PKJS startup wake.
    if (s_ready) invalidate_arrivals();
    begin_session(); send_next(); draw(); return;
  }
  if (!integer(&doc, json_get(&doc, 0, "v"), 1, 1, &v) || !json_equal(&doc, json_get(&doc, 0, "session"), s_session)
    || !integer(&doc, json_get(&doc, 0, "id"), 1, UINT32_MAX, &id)
    || !integer(&doc, json_get(&doc, 0, "part"), 0, 31, &part)
    || !integer(&doc, json_get(&doc, 0, "total"), 1, 32, &total) || part >= total
    || !json_string(&doc, json_get(&doc, 0, "text"), s_chunk, sizeof(s_chunk))) return;
  uint32_t now = now_seconds(), packet_id = (uint32_t)id;
  size_t length = strlen(s_chunk);
  bool accepted = false;
  if (packet_id <= s_last_id) accepted = true;
  else {
    if (s_next_part && now - s_progress > 20) s_next_part = 0;
    if (!s_next_part || packet_id != s_batch_id) {
      if (part != 0 || (s_next_part && packet_id < s_batch_id)) return;
      s_batch_id = packet_id; s_batch_length = 0; s_next_part = 0; s_total_parts = total;
    }
    if (s_total_parts != total) { s_next_part = 0; return; }
    if (part < s_next_part) accepted = part == s_next_part - 1 && length == s_last_length && !memcmp(s_batch + s_last_start, s_chunk, length);
    else {
      if (part != s_next_part || s_batch_length + length > 5000) { s_next_part = 0; return; }
      s_last_start = s_batch_length; s_last_length = length;
      memcpy(s_batch + s_batch_length, s_chunk, length + 1); s_batch_length += length;
      s_next_part++; s_progress = now;
      if (s_next_part == s_total_parts) {
        s_next_part = 0;
        if (!logical_message(s_batch, s_batch_length)) return;
        s_last_id = packet_id;
      }
      accepted = true;
    }
  }
  if (accepted) { s_ack_id = packet_id; s_ack_part = part; s_ack_pending = true; send_next(); }
}
static void send_next(void) {
  if (s_outbox_busy) return;
  SendType type = s_ack_pending ? SEND_ACK : s_need_hello ? SEND_HELLO : s_need_watch && s_ready ? SEND_WATCH : s_need_catalog && s_ready ? SEND_CATALOG : s_export_pending && s_ready ? SEND_SETTINGS : SEND_NONE;
  if (type == SEND_NONE) return;
  int length = snprintf(s_outgoing, sizeof(s_outgoing), "{\"v\":1,\"session\":\"%s\",", s_session);
  if (type == SEND_ACK) length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "\"type\":\"ack\",\"id\":%lu,\"part\":%u}", (unsigned long)s_ack_id, s_ack_part);
  else if (type == SEND_HELLO) {
    s_hello_at = (int64_t)now_seconds() * 1000; s_last_hello = now_seconds();
    length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "\"type\":\"hello\",\"now\":%lu000}", (unsigned long)(s_hello_at / 1000));
  } else if (type == SEND_CATALOG) length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "\"type\":\"catalog\"}");
  else if (type == SEND_SETTINGS) {
    const char *locale = i18n_get_system_locale();
    if (!locale || strlen(locale) > 15 || strspn(locale, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(locale)) locale = "";
    length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length,
      "\"type\":\"settings-state\",\"snapshot\":%lu,\"revision\":%lu,\"catalog\":%lu,\"part\":%u,\"request\":%lu,\"status\":\"%s\",\"writable\":%s,\"locale\":\"%s\",\"favorites\":[",
      (unsigned long)s_snapshot, (unsigned long)s_revision, (unsigned long)s_catalog_id, s_export_part,
      (unsigned long)s_export_request, SETTINGS_STATUS[s_export_status], favorites_writable() ? "true" : "false",
      locale);
    for (int i = 0; i < 4; i++) {
      const Favorite *f = &s_favorites[s_export_part * 4 + i];
      length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "%s", i ? "," : "");
      if (f->version) length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "[\"%s\",\"%s\",\"%s\"]", f->station, f->line, f->direction);
      else length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "null");
    }
    length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "]}");
  } else {
    const Favorite *f = &s_favorites[s_selected];
    if (f->version) length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "\"type\":\"watch\",\"favorite\":{\"station\":\"%s\",\"line\":\"%s\",\"direction\":\"%s\"}}", f->station, f->line, f->direction);
    else length += snprintf(s_outgoing + length, sizeof(s_outgoing) - length, "\"type\":\"watch\",\"favorite\":null}");
  }
  if (length < 0 || length >= (int)sizeof(s_outgoing)) return;
  DictionaryIterator *iterator;
  if (app_message_outbox_begin(&iterator) != APP_MSG_OK) return;
  if (dict_write_cstring(iterator, MESSAGE_KEY_DATA, s_outgoing) != DICT_OK) return;
  s_sending = type; s_sending_session = s_session_counter; s_sent_ack_id = s_ack_id; s_sent_ack_part = s_ack_part;
  s_outbox_busy = app_message_outbox_send() == APP_MSG_OK;
  if (s_outbox_busy) {
    if (type == SEND_ACK) s_ack_pending = false;
    else if (type == SEND_HELLO) s_need_hello = false;
    else if (type == SEND_WATCH) s_need_watch = false;
    else if (type == SEND_CATALOG) s_need_catalog = false;
    else if (type == SEND_SETTINGS) { s_export_pending = false; s_export_at = now_seconds(); }
  }
}
static void outbox_sent(DictionaryIterator *iterator, void *context) {
  (void)iterator; (void)context;
  s_sending = SEND_NONE; s_outbox_busy = false; send_next();
}
static void outbox_failed(DictionaryIterator *iterator, AppMessageResult reason, void *context) {
  (void)iterator; (void)reason; (void)context;
  if (s_sending_session == s_session_counter) {
    if (s_sending == SEND_ACK && !s_ack_pending) { s_ack_pending = true; s_ack_id = s_sent_ack_id; s_ack_part = s_sent_ack_part; }
    else if (s_sending == SEND_HELLO) s_need_hello = true;
    else if (s_sending == SEND_WATCH) s_need_watch = true;
    else if (s_sending == SEND_CATALOG) s_need_catalog = true;
    else if (s_sending == SEND_SETTINGS) s_export_pending = s_export_part < 4;
  }
  s_sending = SEND_NONE; s_outbox_busy = false;
}
static void begin_session(void) {
  snprintf(s_session, sizeof(s_session), "%lx-%lx-%lx", (unsigned long)now_seconds(), (unsigned long)rand(), (unsigned long)++s_session_counter);
  s_ready = false; s_generation_known = false; s_source = SOURCE_CONNECTING; s_need_hello = true; s_need_watch = false; s_need_catalog = false;
  s_ack_pending = false; s_next_part = 0; s_last_id = 0; s_error[0] = 0; s_error_key = s_messaging_failed ? UI_ERROR_PHONE_MESSAGING : UI_NONE; s_attempt = now_seconds();
  s_export_part = 4; s_export_pending = false; s_request_id = 0; s_request_hash = 0; s_request_status = SETTINGS_READY; s_catalog_id = 0;
  for (int i = 0; i < MAX_FAVORITES; i++) { s_arrivals[i].live = false; s_arrivals[i].source_at = 0; }
  send_next(); draw();
}
static void go(View view, bool push) {
  touch_cancel();
  if (push && s_history_count < ARRAY_LENGTH(s_history)) s_history[s_history_count++] = (History){ s_view, s_row };
  s_view = view; s_row = 0; draw();
}
static void notice(UiKey key) { s_notice = key; go(NOTICE, true); }
static void back(void) {
  touch_cancel();
  if (s_view == EMPTY || s_view == FAVORITES) { persist_cache(true); window_stack_pop(true); return; }
  if (s_view == ARRIVALS) { s_history_count = 0; go(FAVORITES, false); return; }
  if (s_history_count) { History h = s_history[--s_history_count]; s_view = h.view; s_row = h.row; draw(); }
  else go(s_favorites[s_selected].version ? ARRIVALS : EMPTY, false);
}
static int draft_station_at(int row) {
  if (s_draft_line >= s_line_count || row < 0) return -1;
  // Keep the catalogue's alphabetical order within the chosen line.
  for (int i = 0; i < s_station_count; i++) if ((s_stations[i].lines & (1u << s_draft_line)) && row-- == 0) return i;
  return -1;
}
static int draft_direction_at(int row) {
  if (s_draft_station >= s_station_count || s_draft_line >= s_line_count || row < 0
    || !(s_stations[s_draft_station].lines & (1u << s_draft_line))) return -1;
  int targets[2] = { s_lines[s_draft_line].stations[0], s_lines[s_draft_line].stations[s_lines[s_draft_line].count - 1] };
  for (int i = 0; i < 2; i++) if (targets[i] != s_draft_station && row-- == 0) return targets[i];
  return -1;
}
static int row_count(void) {
  switch (s_view) {
    case FAVORITES: return favorite_count() + 2;
    case STATIONS: return s_draft_line < s_line_count ? s_lines[s_draft_line].count : 0;
    case LINES: return s_line_count;
    case DIRECTIONS: return draft_direction_at(0) < 0 ? 0 : draft_direction_at(1) >= 0 ? 2 : 1;
    case ACTIONS: case REMOVE: return 2;
    default: return 0;
  }
}
static void select_favorite(int slot) {
  touch_cancel();
  if (slot < 0) return;
  bool same_station = s_favorites[s_selected].version && !strcmp(s_favorites[s_selected].station, s_favorites[slot].station);
  persist_cache(true); s_selected = slot; save_selection(); s_attempt = now_seconds();
  if (!same_station) s_arrivals[slot].live = false;
  if (has_predictions(&s_arrivals[slot], now_seconds())) s_dirty = true;
  s_need_watch = true; s_last_sync = now_seconds();
  s_switches++;
  if (s_switches == 1 || s_switches % 16 == 0) log_memory("switch");
  send_next(); draw();
}
static void add_favorite(void) {
  int direction = draft_direction_at(s_row);
  if (direction < 0) { notice(UI_NOTICE_DIRECTION_UNAVAILABLE); return; }
  Favorite favorite = { .version = FORMAT };
  copy_label(favorite.station, sizeof(favorite.station), s_stations[s_draft_station].id);
  copy_label(favorite.line, sizeof(favorite.line), s_lines[s_draft_line].id);
  copy_label(favorite.direction, sizeof(favorite.direction), s_stations[direction].id);
  int slot = -1;
  for (int i = 0; i < MAX_FAVORITES; i++) if (s_favorites[i].version && favorite_equal(&favorite, &s_favorites[i])) { slot = i; break; }
  if (slot < 0) {
    for (int i = 0; i < MAX_FAVORITES; i++) if (!s_favorites[i].version) { slot = i; break; }
    if (slot < 0) { notice(UI_NOTICE_FAVOURITE_LIMIT); return; }
    memcpy(s_settings_draft, s_favorites, sizeof(s_favorites)); s_settings_draft[slot] = favorite;
    FavoriteSave saved = favorites_save(s_settings_draft);
    if (saved != FAVORITES_SAVED) { s_storage_error = true; notice(saved == FAVORITES_UNKNOWN ? UI_NOTICE_SETTINGS_UNKNOWN : UI_NOTICE_SAVE_FAILED); return; }
    s_storage_error = false; s_favorites[slot] = favorite; memset(&s_arrivals[slot], 0, sizeof(Arrival));
    favorites_changed();
  }
  s_history_count = 0; go(ARRIVALS, false); select_favorite(slot);
}
static void select(void) {
  touch_cancel();
  if (s_view == ARRIVALS) { go(ACTIONS, true); return; }
  if (s_view == NOTICE) { back(); return; }
  int count = row_count();
  if (count && s_row >= count) { s_row = 0; draw(); return; }
  if (s_view == EMPTY) {
    if (s_station_count) { s_history_count = 0; go(LINES, true); }
    else begin_session();
  } else if (s_view == FAVORITES) {
    int count = favorite_count();
    if (s_row < count) { int slot = favorite_at(s_row); s_history_count = 0; go(ARRIVALS, false); select_favorite(slot); }
    else if (s_row == count) {
      if (count == MAX_FAVORITES) notice(UI_NOTICE_FAVOURITE_LIMIT);
      else if (!s_station_count) notice(UI_NOTICE_CATALOG_UNAVAILABLE);
      else go(LINES, true);
    } else { invalidate_arrivals(); begin_session(); }
  } else if (s_view == LINES) {
    if (s_row >= s_line_count) notice(UI_NOTICE_LINE_UNAVAILABLE);
    else { s_draft_line = s_row; s_draft_station = MAX_STATIONS; go(STATIONS, true); }
  } else if (s_view == STATIONS) {
    int station = draft_station_at(s_row);
    if (station < 0) notice(UI_NOTICE_STATION_UNAVAILABLE);
    else { s_draft_station = station; go(DIRECTIONS, true); }
  }
  else if (s_view == DIRECTIONS) add_favorite();
  else if (s_view == ACTIONS) {
    if (s_row == 0) { invalidate_arrivals(); begin_session(); back(); }
    else go(REMOVE, true);
  } else if (s_view == REMOVE) {
    if (!s_row) back();
    else {
      memcpy(s_settings_draft, s_favorites, sizeof(s_favorites)); memset(&s_settings_draft[s_selected], 0, sizeof(Favorite));
      FavoriteSave saved = favorites_save(s_settings_draft);
      if (saved != FAVORITES_SAVED) { s_storage_error = true; notice(saved == FAVORITES_UNKNOWN ? UI_NOTICE_SETTINGS_UNKNOWN : UI_NOTICE_REMOVE_FAILED); return; }
      s_storage_error = false;
      char previous_station[sizeof(s_favorites[s_selected].station)];
      memcpy(previous_station, s_favorites[s_selected].station, sizeof(previous_station));
      invalidate_disk(&s_favorites[s_selected], false); memset(&s_favorites[s_selected], 0, sizeof(Favorite)); memset(&s_arrivals[s_selected], 0, sizeof(Arrival));
      s_selected = favorite_count() ? favorite_at(0) : 0;
      // A different station needs a fresh update before its retained data is LIVE.
      if (strcmp(previous_station, s_favorites[s_selected].station)) s_arrivals[s_selected].live = false;
      favorites_changed();
      save_selection(); s_history_count = 0; go(FAVORITES, false); s_need_watch = true; send_next();
    }
  }
}
static void click_select(ClickRecognizerRef recognizer, void *context) { (void)recognizer; (void)context; select(); draw(); }
static void click_back(ClickRecognizerRef recognizer, void *context) { (void)recognizer; (void)context; back(); }
static void move(int delta) {
  touch_cancel();
  if (s_view == ARRIVALS) {
    int count = favorite_count();
    if (count) select_favorite(favorite_at((favorite_ordinal() + count + delta) % count));
  } else {
    int count = row_count();
    if (count) s_row = (s_row + count + delta) % count;
  }
  draw();
}
static void click_up(ClickRecognizerRef recognizer, void *context) { (void)recognizer; (void)context; move(-1); }
static void click_down(ClickRecognizerRef recognizer, void *context) { (void)recognizer; (void)context; move(1); }
static void click_config(void *context) {
  (void)context;
  window_single_click_subscribe(BUTTON_ID_SELECT, click_select);
  window_single_click_subscribe(BUTTON_ID_BACK, click_back);
  window_single_repeating_click_subscribe(BUTTON_ID_UP, 160, click_up);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, 160, click_down);
}
static GRect content_rect(int width) {
  int top = PBL_IF_ROUND_ELSE(48, 24);
  return GRect(0, top, width, PBL_IF_ROUND_ELSE(226, 202) - top);
}
static GRect menu_row_rect(int row, int width) {
  return GRect(0, PBL_IF_ROUND_ELSE(86, 61) + row * 34, width, 34);
}
#ifdef PBL_TOUCH
static bool touch_in_content(GPoint point) {
  GRect bounds = layer_get_bounds(s_layer), content = content_rect(bounds.size.w);
  if (!grect_contains_point(&bounds, &point) || !grect_contains_point(&content, &point)) return false;
  if (PBL_IF_ROUND_ELSE(true, false)) {
    int32_t dx = point.x - bounds.size.w / 2, dy = point.y - bounds.size.h / 2;
    int32_t radius = (bounds.size.w < bounds.size.h ? bounds.size.w : bounds.size.h) / 2;
    if (dx * dx + dy * dy > radius * radius) return false;
  }
  return true;
}
static int touch_row_at(GPoint point) {
  int first = (s_row / MENU_ROWS) * MENU_ROWS, count = row_count();
  int width = layer_get_bounds(s_layer).size.w;
  for (int i = first; i < count && i < first + MENU_ROWS; i++) {
    GRect row = menu_row_rect(i - first, width);
    if (grect_contains_point(&row, &point)) return i;
  }
  return -1;
}
static void touch_contact(const TouchEvent *event, void *context) {
  (void)context;
  if (event->type == TouchEvent_Touchdown) {
    touch_cancel();
    GPoint point = GPoint(event->x, event->y);
    if (!event->non_navigational && s_focused && touch_service_is_enabled() &&
        window_stack_get_top_window() == s_window && touch_in_content(point)) {
      s_touch_row = touch_row_at(point);
      s_touch_armed = true;
    }
  } else if (event->non_navigational) {
    touch_cancel();
  }
  // Completion consumes the contact; leaving liftoff alone avoids depending on
  // whether the SDK dispatches its recognizer callbacks before or after this observer.
}
static bool touch_completed(RecognizerEvent event) {
  if (event == RecognizerEvent_Cancelled) touch_cancel();
  if (event != RecognizerEvent_Completed || !s_touch_armed || !s_focused ||
      window_stack_get_top_window() != s_window || !touch_service_is_enabled()) return false;
  touch_cancel(); // One action per contact, including entry into removal confirmation.
  return true;
}
static void touch_tap(const Recognizer *recognizer, RecognizerEvent event) {
  if (!touch_completed(event)) return;
  GPoint point = tap_recognizer_get_tap_point(recognizer);
  if (!touch_in_content(point)) return;
  if (row_count()) {
    int row = touch_row_at(point);
    if (row < 0 || row != s_touch_row) return;
    s_row = row;
  }
  select(); draw();
}
static void touch_swipe(const Recognizer *recognizer, RecognizerEvent event) {
  if (!touch_completed(event)) return;
  switch (swipe_recognizer_get_direction(recognizer)) {
    case SwipeDirection_Up: move(1); break;
    case SwipeDirection_Down: move(-1); break;
    case SwipeDirection_Right: back(); break;
    default: break;
  }
}
static void touch_set_active(bool active) {
  touch_cancel();
  if (!s_touch_ready) return;
  touch_service_unsubscribe();
  if (active && touch_service_is_enabled()) touch_service_subscribe(touch_contact, NULL);
}
static void touch_load(Window *window) {
  WatchInfoVersion version = watch_info_get_firmware_version();
  // Older 4.33 firmware can crash when enabling the SDK recognizer dispatcher.
  if (version.major < 4 || (version.major == 4 &&
      (version.minor < 33 || (version.minor == 33 && version.patch < 2)))) return;
  Recognizer *tap = tap_recognizer_create(touch_tap, NULL);
  Recognizer *swipe = swipe_recognizer_create(touch_swipe, NULL,
    SwipeDirection_Up | SwipeDirection_Down | SwipeDirection_Right);
  if (!tap || !swipe) {
    if (tap) recognizer_destroy(tap);
    if (swipe) recognizer_destroy(swipe);
    APP_LOG(APP_LOG_LEVEL_WARNING, "Metro touch unavailable; buttons active");
    return;
  }
  window_set_touch_bridge_disabled(window, true);
  app_touch_navigation_enable(true);
  window_attach_recognizer(window, tap);
  window_attach_recognizer(window, swipe);
  s_touch_ready = true; // The window owns both recognizers until destruction.
}
static void touch_appear(Window *window) { (void)window; touch_set_active(s_focused); }
static void touch_disappear(Window *window) { (void)window; touch_set_active(false); }
#endif
static void rect(GContext *ctx, GColor color, int x, int y, int width, int height) {
  graphics_context_set_fill_color(ctx, color); graphics_fill_rect(ctx, GRect(x, y, width, height), 0, GCornerNone);
}
static void text(GContext *ctx, const char *value, const char *font, int x, int y, int width, int height, GColor color) {
  graphics_context_set_text_color(ctx, color);
  graphics_draw_text(ctx, value, fonts_get_system_font(font), GRect(x, y, width, height), GTextOverflowModeTrailingEllipsis,
    PBL_IF_ROUND_ELSE(GTextAlignmentCenter, GTextAlignmentLeft), NULL);
}
static int text_width(const char *value, const char *font, int height) {
  // Measure bounded ETA strings before screen-width wrapping/ellipsis.
  return graphics_text_layout_get_content_size(value, fonts_get_system_font(font), GRect(0, 0, 1024, height),
    GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter).w;
}
static void train(GContext *ctx, int x, int y, uint32_t now) {
  rect(ctx, GColorLightGray, x, y + 17, 30, 1);
  static const int phase[] = {0, 2, 4, 2}; x += phase[s_focused ? (now - s_attempt) % 4 : 0];
  rect(ctx, GColorBlack, x + 6, y, 10, 2); rect(ctx, GColorBlack, x + 2, y + 3, 18, 11);
  rect(ctx, GColorWhite, x + 5, y + 5, 4, 4); rect(ctx, GColorWhite, x + 13, y + 5, 4, 4);
  rect(ctx, GColorBlack, x + 5, y + 14, 3, 2); rect(ctx, GColorBlack, x + 14, y + 14, 3, 2);
}
static void arrival_label(const Prediction *p, uint32_t now, char *value, size_t size, char *unit, size_t unit_size) {
  value[0] = 0; unit[0] = 0;
  if (!prediction_valid(p, now)) return;
  double elapsed = now - p->received, multiplier = p->units == 'm' ? 60 : 1;
  double seconds = fmax(0, p->type == 't' ? p->value - now : p->value * multiplier - elapsed);
  copy_label(unit, unit_size, "min");
  if (!seconds && (p->type == 'e' || p->type == 't')) { copy_label(value, size, localization_get(UI_ARRIVAL_DUE)); copy_label(unit, unit_size, localization_get(UI_ARRIVAL_ESTIMATED_NOW)); }
  else if (p->type == 'i') snprintf(value, size, "%d–%d", (int)floor(seconds / 60), (int)ceil(fmax(0, p->upper * multiplier - elapsed) / 60));
  else if (p->type == 'l' || p->type == 'm') snprintf(value, size, "%c%d", p->type == 'l' ? '<' : '>', p->type == 'l' ? (int)ceil(seconds / 60) : (int)floor(seconds / 60));
  else if (p->units == 'm') snprintf(value, size, "~%d", (int)ceil(seconds / 60));
  else if (seconds < 60) { snprintf(value, size, "%d", (int)ceil(seconds)); copy_label(unit, unit_size, localization_get(UI_ARRIVAL_SECONDS)); }
  else { int rounded = ceil(seconds); snprintf(value, size, "%d:%02d", rounded / 60, rounded % 60); }
}
static UiKey stage(void) {
  if (!s_ready) return UI_STAGE_PHONE;
  if (!s_station_count) return UI_STAGE_STATIONS;
  return s_source == SOURCE_CONNECTING ? UI_STAGE_FEED : UI_STAGE_ARRIVALS;
}
static UiKey status(uint32_t now) {
  const Arrival *arrival = &s_arrivals[s_selected];
  if (has_predictions(arrival, now)) return s_ready && s_source == SOURCE_CONNECTED && arrival->live ? UI_STATUS_LIVE : UI_STATUS_SAVED;
  if (s_error_key || s_error[0] || s_source == SOURCE_DISCONNECTED) return UI_STATUS_UNAVAILABLE;
  if (arrival->seen) {
    for (int i = 0; i < 3; i++) if (arrival->predictions[i].valid) return UI_STATUS_STALE;
    return UI_STATUS_NO_ESTIMATE;
  }
  if (now - s_attempt >= 15) return UI_STATUS_UNAVAILABLE;
  return !s_ready ? UI_STATUS_CONNECTING : UI_STATUS_LOADING;
}
static void menu_label(int row, char *title, size_t size, char *detail, size_t detail_size) {
  detail[0] = 0;
  if (s_view == FAVORITES) {
    int count = favorite_count();
    if (row < count) { Labels labels = labels_for(&s_favorites[favorite_at(row)]); copy_label(title, size, labels.station); copy_label(detail, detail_size, labels.direction); }
    else copy_label(title, size, row == count ? localization_get(UI_MENU_ADD_FAVOURITE) : localization_get(UI_MENU_RETRY_DATA));
  } else if (s_view == STATIONS) { int station = draft_station_at(row); copy_label(title, size, station >= 0 ? s_stations[station].name : localization_get(UI_MENU_UNAVAILABLE)); }
  else if (s_view == LINES) copy_label(title, size, row < s_line_count ? s_lines[row].name : localization_get(UI_MENU_UNAVAILABLE));
  else if (s_view == DIRECTIONS) { int direction = draft_direction_at(row); copy_label(title, size, direction >= 0 ? s_stations[direction].name : localization_get(UI_MENU_UNAVAILABLE)); }
  else if (s_view == ACTIONS) copy_label(title, size, row ? localization_get(UI_MENU_REMOVE_FAVOURITE) : localization_get(UI_MENU_RETRY_LIVE));
  else copy_label(title, size, row ? localization_get(UI_MENU_REMOVE_CONFIRM) : localization_get(UI_MENU_KEEP_FAVOURITE));
}
static void update_layer(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  int width = bounds.size.w, height = bounds.size.h;
  const bool round = PBL_IF_ROUND_ELSE(true, false);
  int margin = round ? 24 : 10, content_width = round ? width - 48 : 182;
  int title_y = round ? 50 : 28;
  GRect content = content_rect(width);
  uint32_t now = now_seconds();
  char clock[8], footer[64] = "", value[24], unit[20], buffer[192];
  clock_copy_time_string(clock, sizeof(clock));
  UiKey header = s_view == ARRIVALS ? status(now) : s_view == EMPTY && !s_station_count ? now - s_attempt >= 15 ? UI_STATUS_UNAVAILABLE : UI_STATUS_CONNECTING : UI_NONE;
  Labels labels = { .color = GColorBlack };
  if (s_view == ARRIVALS && s_favorites[s_selected].version) labels = labels_for(&s_favorites[s_selected]);
  GColor header_ink = gcolor_legible_over(labels.color);
  rect(ctx, GColorWhite, 0, 0, width, height); rect(ctx, labels.color, 0, 0, width, content.origin.y);
  text(ctx, header ? localization_get(header) : "METRO LISBOA", FONT_KEY_GOTHIC_14_BOLD, round ? 54 : 8, round ? 24 : 3, round ? 108 : 144, 22, header_ink);
  text(ctx, clock, FONT_KEY_GOTHIC_14, round ? 170 : 155, round ? 24 : 3, round ? 40 : 43, 22, header_ink);
  if (s_view == ARRIVALS && s_favorites[s_selected].version) {
    text(ctx, labels.station, strlen(labels.station) > 21 ? FONT_KEY_GOTHIC_18_BOLD : FONT_KEY_GOTHIC_24_BOLD, margin, title_y, content_width, 31, GColorBlack);
    snprintf(buffer, sizeof(buffer), "→ %s", labels.direction);
    text(ctx, buffer, FONT_KEY_GOTHIC_18, margin, round ? 82 : 59, round ? content_width : 184, 26, GColorBlack);
    const Arrival *arrival = &s_arrivals[s_selected];
    arrival_label(&arrival->predictions[0], now, value, sizeof(value), unit, sizeof(unit));
    // Numeric system fonts lack the approximation, range and bound symbols.
    char prefix[2] = { value[0] && strchr("~<>", value[0]) ? value[0] : 0, 0 };
    bool numeric = prefix[0] || (value[0] >= '0' && value[0] <= '9' && arrival->predictions[0].type != 'i');
    bool show_unit = unit[0] && !strchr(value, ':') && strcmp(value, localization_get(UI_ARRIVAL_DUE));
    const char *primary = value[0] ? value + (prefix[0] ? 1 : 0) : "--:--";
    int prefix_width = prefix[0] ? text_width(prefix, FONT_KEY_GOTHIC_28_BOLD, 40) + 2 : 0;
    int unit_width = show_unit ? text_width(unit, FONT_KEY_GOTHIC_18, 34) : 0;
    int gap = show_unit ? 8 : 0, available = content_width - prefix_width - unit_width - gap;
    const char *font = numeric ? FONT_KEY_LECO_60_BOLD_NUMBERS_AM_PM : FONT_KEY_GOTHIC_28_BOLD;
    int font_size = numeric ? 60 : 28;
    if (numeric && text_width(primary, font, 75) > available) {
      font = FONT_KEY_ROBOTO_BOLD_SUBSET_49; font_size = 49;
    }
    if (numeric && text_width(primary, font, 75) > available) {
      font = FONT_KEY_BITHAM_42_BOLD; font_size = 42;
    }
    if (text_width(primary, font, 75) > available) {
      font = FONT_KEY_GOTHIC_24_BOLD; font_size = 24;
    }
    int value_width = text_width(primary, font, 75);
    int value_x = round ? (width - prefix_width - value_width - gap - unit_width) / 2 : margin;
    if (prefix[0]) text(ctx, prefix, FONT_KEY_GOTHIC_28_BOLD, value_x, round ? 136 : 113, prefix_width, 40, GColorBlack);
    value_x += prefix_width;
    int value_y = (round ? 108 : 85) + 60 - font_size;
    text(ctx, primary, font, value_x, value_y, value_width, font_size + 15, GColorBlack);
    if (show_unit) text(ctx, unit, FONT_KEY_GOTHIC_18, value_x + value_width + gap, round ? 148 : 125, unit_width, 34, GColorBlack);
    buffer[0] = 0;
    for (int p = 1; p < 3; p++) {
      char next[24], next_unit[20], entry[48];
      arrival_label(&arrival->predictions[p], now, next, sizeof(next), next_unit, sizeof(next_unit));
      if (!next[0]) continue;
      snprintf(entry, sizeof(entry), "%s%s%s", next, strchr(next, ':') ? "" : " ", strchr(next, ':') ? "" : next_unit);
      size_t used = strlen(buffer); snprintf(buffer + used, sizeof(buffer) - used, "%s%s", used ? "   /   " : "", entry);
    }
    bool waiting = !arrival->live && (!arrival->seen || has_predictions(arrival, now)) && !(s_error_key || s_error[0]) && s_source != SOURCE_DISCONNECTED;
    bool loading = waiting && now - s_attempt < 15;
    if (!buffer[0] && !loading) copy_label(buffer, sizeof(buffer), !strcmp(value, localization_get(UI_ARRIVAL_DUE)) ? unit : (s_error_key || s_error[0]) ? error_text() : header == UI_STATUS_STALE ? localization_get(UI_ARRIVAL_WAITING_FRESH) : header == UI_STATUS_NO_ESTIMATE ? localization_get(UI_ARRIVAL_NO_LIVE_ESTIMATE) : localization_get(UI_ARRIVAL_WAITING));
    text(ctx, buffer, FONT_KEY_GOTHIC_18, margin, round ? 178 : 159, content_width, 24, GColorBlack);
    if (loading) {
      train(ctx, round ? 83 : 10, round ? 205 : 182, now);
      text(ctx, localization_get(UI_ARRIVAL_UPDATING), FONT_KEY_GOTHIC_14, round ? 119 : 46, round ? 205 : 182, round ? 80 : 146, 20, GColorBlack);
    }
    snprintf(footer, sizeof(footer), round ? localization_get(UI_FOOTER_ACTIONS_ROUND) : localization_get(UI_FOOTER_ACTIONS), favorite_ordinal() + 1, favorite_count());
  } else if (s_view == EMPTY) {
    text(ctx, localization_get(UI_EMPTY_TITLE), FONT_KEY_GOTHIC_24_BOLD, margin, title_y, content_width, 31, GColorBlack);
    if (!s_station_count && !(s_error_key || s_error[0]) && now - s_attempt < 15) {
      train(ctx, round ? 44 : 10, round ? 112 : 85, now);
      text(ctx, localization_get(stage()), FONT_KEY_GOTHIC_14, round ? 80 : 46, round ? 108 : 81, round ? 158 : 146, 30, GColorBlack);
    } else text(ctx, s_station_count ? localization_get(UI_EMPTY_DESCRIPTION) : (s_error_key || s_error[0]) ? error_text() : localization_get(UI_EMPTY_RETRY),
      FONT_KEY_GOTHIC_18, round ? 32 : 10, round ? 90 : 65, round ? 196 : 182, round ? 124 : 125, GColorBlack);
    copy_label(footer, sizeof(footer), localization_get(UI_FOOTER_ADD_RETRY));
  } else if (s_view == NOTICE) {
    text(ctx, "Metro", FONT_KEY_GOTHIC_24_BOLD, margin, title_y, content_width, 31, GColorBlack);
    text(ctx, localization_get(s_notice), FONT_KEY_GOTHIC_18,
      round ? 32 : 10, round ? 90 : 65, round ? 196 : 182, round ? 124 : 132, GColorBlack);
    copy_label(footer, sizeof(footer), localization_get(UI_FOOTER_BACK));
  } else {
    const char *title = s_view == FAVORITES ? localization_get(UI_MENU_FAVOURITES) : s_view == STATIONS ? localization_get(UI_MENU_STATION) : s_view == LINES ? localization_get(UI_MENU_LINE) : s_view == DIRECTIONS ? localization_get(UI_MENU_DIRECTION) : s_view == ACTIONS ? localization_get(UI_MENU_ACTIONS) : localization_get(UI_MENU_REMOVE_TITLE);
    text(ctx, title, FONT_KEY_GOTHIC_24_BOLD, margin, title_y, content_width, 31, GColorBlack);
    int count = row_count(), first = (s_row / MENU_ROWS) * MENU_ROWS;
    for (int i = first; i < count && i < first + MENU_ROWS; i++) {
      char label[81], detail[65]; menu_label(i, label, sizeof(label), detail, sizeof(detail));
      int row = i - first;
      GRect row_bounds = menu_row_rect(row, width);
      int y = row_bounds.origin.y;
      // The fourth row reaches the narrower bottom of the round display.
      int x = round ? row == 3 ? 48 : 24 : 10, span = round ? width - 2 * x : 182;
      bool selected = i == s_row;
      if (selected) rect(ctx, GColorBlack, row_bounds.origin.x, y, row_bounds.size.w, row_bounds.size.h);
      text(ctx, label, FONT_KEY_GOTHIC_18, x, y, span, detail[0] ? 21 : 33, selected ? GColorWhite : GColorBlack);
      if (detail[0]) text(ctx, detail, FONT_KEY_GOTHIC_14, x, y + 17, span, 18, selected ? GColorWhite : GColorBlack);
    }
    snprintf(footer, sizeof(footer), round ? localization_get(UI_FOOTER_CHOOSE_ROUND) : localization_get(UI_FOOTER_CHOOSE), s_row + 1, count);
  }
  int footer_y = content.origin.y + content.size.h;
  rect(ctx, GColorLightGray, 0, footer_y, width, height - footer_y);
  text(ctx, s_storage_error ? localization_get(UI_ERROR_STORAGE) : s_cache_error ? localization_get(UI_ERROR_CACHE) : footer, FONT_KEY_GOTHIC_14_BOLD,
    round ? 62 : 8, round ? 229 : 205, round ? 136 : 190, 23, GColorBlack);
  if (!s_announced) { s_announced = true; APP_LOG(APP_LOG_LEVEL_INFO, "Metro native UI ready"); log_memory("ready"); }
}
static void draw(void) { if (s_layer) layer_mark_dirty(s_layer); }
static void tick(struct tm *time, TimeUnits changed) {
  (void)time; (void)changed;
  uint32_t now = now_seconds();
  if (now < s_last_now || now - s_last_now > 5) { invalidate_arrivals(); begin_session(); }
  s_last_now = now;
  if (!s_ready && now - s_last_hello >= 10) s_need_hello = true;
  if (s_ready && now - s_last_sync >= 15) { s_need_watch = true; if (!s_station_count) s_need_catalog = true; s_last_sync = now; }
  if (s_ready && s_export_part < 4 && now - s_export_at >= 2) s_export_pending = true;
  persist_cache(false); send_next();
  if (s_view == ARRIVALS || (s_view == EMPTY && !s_station_count) || time->tm_sec == 0) draw();
}
static void connection_changed(bool connected) {
  if (!connected) { s_ready = false; s_source = SOURCE_DISCONNECTED; invalidate_arrivals(); s_error_key = UI_ERROR_PHONE_DISCONNECTED; }
  else begin_session();
  draw();
}
static void focus_changed(bool focused) {
  s_focused = focused;
#ifdef PBL_TOUCH
  touch_set_active(focused && window_stack_get_top_window() == s_window);
#endif
  if (!focused) persist_cache(true);
  draw();
}
static void init(void) {
  APP_LOG(APP_LOG_LEVEL_INFO, "Metro locale=%s", i18n_get_system_locale());
  srand(now_seconds() ^ ((uint32_t)time_ms(NULL, NULL) << 16));
  s_tokens = malloc(MAX_JSON_TOKENS * sizeof(JsonToken));
  if (!s_tokens) { APP_LOG(APP_LOG_LEVEL_ERROR, "Metro parser storage unavailable"); return; }
  load_preferences(); s_view = favorite_count() ? ARRIVALS : EMPTY; s_last_now = s_attempt = now_seconds();
  APP_LOG(APP_LOG_LEVEL_INFO, "Metro persistence limit=%lu", (unsigned long)persist_get_max_size());
  s_window = window_create();
  if (!s_window) return;
  window_set_background_color(s_window, GColorWhite); window_set_click_config_provider(s_window, click_config);
#ifdef PBL_TOUCH
  window_set_window_handlers(s_window, (WindowHandlers){ .load = touch_load, .appear = touch_appear, .disappear = touch_disappear });
#endif
  s_layer = layer_create(layer_get_bounds(window_get_root_layer(s_window)));
  if (!s_layer) return;
  layer_set_update_proc(s_layer, update_layer); layer_add_child(window_get_root_layer(s_window), s_layer);
  app_message_register_inbox_received(receive_packet); app_message_register_outbox_sent(outbox_sent); app_message_register_outbox_failed(outbox_failed);
  s_messaging_failed = app_message_open(4096, 1024) != APP_MSG_OK;
  connection_service_subscribe((ConnectionHandlers){ .pebble_app_connection_handler = connection_changed });
  app_focus_service_subscribe(focus_changed); tick_timer_service_subscribe(SECOND_UNIT, tick);
  window_stack_push(s_window, true); begin_session();
}
static void deinit(void) {
#ifdef PBL_TOUCH
  if (s_touch_ready) {
    touch_set_active(false);
    app_touch_navigation_enable(false);
    s_touch_ready = false;
  }
#endif
  persist_cache(true); tick_timer_service_unsubscribe(); connection_service_unsubscribe(); app_focus_service_unsubscribe(); app_message_deregister_callbacks();
  if (s_layer) layer_destroy(s_layer);
  if (s_window) window_destroy(s_window);
  free(s_tokens); s_tokens = NULL;
}
int main(void) { init(); if (s_window && s_layer) app_event_loop(); deinit(); return 0; }
