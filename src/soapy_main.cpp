/* skimmer-soapy — direct, headless SoapySDR source for skimmer-for-linux.
 *
 * One selected decoder (CW or RTTY), optional automatic frequency hopping,
 * CW-Skimmer Telnet feed and a LAN HTTP status dashboard.
 * The RBN feed is local; it does not upload spots to the Reverse Beacon Network.
 */
#include <SoapySDR/Constants.h>
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Types.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdint>
#include <csignal>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <ctime>
#include <map>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <regex>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>
#include <curl/curl.h>
#include <cairo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <limits>

extern "C" {
#include "engine/pipeline.h"
#include "engine/station.h"
#include "engine/rbn_feed.h"
}
#include "ohfd/bridge.hpp"

extern "C" {
}

namespace {
volatile std::sig_atomic_t running = 1;
bool verbose_output = false;
const auto process_start = std::chrono::steady_clock::now();
void on_signal(int) { running = 0; }

struct HopEntry {
  double frequency_hz = 0.0;
  unsigned dwell_s = 60;
};

struct Options {
  std::string device = "driver=sdrplay";
  std::string call = "N0CALL";
  std::string log;                 // disabled unless --log is supplied
  std::string diag_log;            // disabled unless --diag-log is supplied
  std::string mode = "cw";
  std::string hop_file;
  std::string ohfd_binary;
  std::string ohfd_grid;
  std::string ohfd_log;
  double ohfd_dial_hz = 0.0; // 0 follows the current SDR centre as USB dial
  bool ohfd_directory = false;
  bool ohfd_pskreporter = false;
  double frequency = 14050000.0;
  double rate = 192000.0;
  double gain = -1.0;                 // -1 = driver automatic gain
  unsigned port = 7300;
  unsigned dwell_s = 60;
  unsigned respot_s = 600;
  double min_confidence = 0.85;
  unsigned http_port = 8080;
  bool invert_iq = false;
  bool list_devices = false;
  bool http_enabled = true;
  bool verbose = false;
  std::vector<HopEntry> hops;
};

struct HistoryRecord {
  std::time_t timestamp = 0;
  std::string call, mode;
  double freq_hz = 0, speed = 0, snr_db = 0, score = 0;
  bool cq = false;
  unsigned reports = 0;
};

using HeatmapDay = std::array<std::array<unsigned, 24>, 12>;

struct SolarSnapshot {
  bool available = false;
  double solar_flux = 0.0;
  double a_index = 0.0;
  double k_index = 0.0;
  double sunspots = 0.0;
  std::string xray = "n/a";
  std::time_t updated = 0;
};

struct MonitorState {
  std::atomic<uint64_t> iq_samples{0};
  std::atomic<uint64_t> iq_overflows{0};
  std::atomic<uint64_t> decoded_events{0};
  std::atomic<uint64_t> retunes{0};
  std::mutex mutex;
  std::string mode = "CW";
  std::map<std::string, SkimStation> stations;
  std::deque<HistoryRecord> history;
  std::map<std::string, unsigned> persisted_reports;
  std::map<std::string, std::array<unsigned, 24>> heatmap_counts;
  std::array<long long, 24> heatmap_hours{};
  HeatmapDay daily_heatmap{};
  std::string daily_heatmap_date;
  std::deque<std::pair<std::string, HeatmapDay>> pending_heatmap_archives;
  std::string heatmap_archive_dir;
  std::string history_path;
  std::mutex history_mutex;
  SolarSnapshot solar;
  std::mutex solar_mutex;
  std::map<std::string, std::array<uint64_t,24>> decode_trend_counts;
  std::map<std::string, std::array<long long,24>> decode_trend_hours;
  std::mutex trend_mutex;
  double frequency_hz = 14050000.0;
  double sample_rate = 192000.0;
  bool hopping = false;
  size_t hop_index = 0;
  size_t hop_count = 0;
  unsigned dwell_s = 60;
  unsigned respot_s = 600;
  double next_hop_s = -1.0;
  double min_confidence = 0.85;
  std::deque<std::string> control_commands; // HTTP UI -> capture thread
};

bool parse_double(const char *s, double &v) {
  char *end = nullptr;
  v = std::strtod(s, &end);
  return end && *end == '\0' && std::isfinite(v);
}

bool parse_uint(const char *s, unsigned &v) {
  char *end = nullptr;
  unsigned long n = std::strtoul(s, &end, 10);
  if (!end || *end || n == 0 || n > 65535) return false;
  v = static_cast<unsigned>(n);
  return true;
}

void usage(const char *argv0) {
  std::cout
      << "Usage: " << argv0 << " [options]\n"
      << "  --device KWARGS   Soapy device args (default: driver=sdrplay)\n"
      << "  --freq HZ         RF centre frequency (default: 14050000)\n"
      << "  --rate HZ         IQ rate: 192000, 384000 or 768000\n"
      << "  --mode MODE       cw or rtty (default: cw)\n"
      << "  --hop-file FILE   Automatic hop list: one 'frequency_hz [dwell_s]' per line\n"
      << "  --dwell SEC       Default dwell for hop entries (default: 60)\n"
      << "  --respot SEC      RBN re-spot interval while still heard (default: 600)\n"
      << "  --min-confidence N  Minimum mean decoder confidence for spots, 0..1 (default: 0.85; 0 disables)\n"
      << "  --gain DB         Manual overall gain; omit for automatic gain\n"
      << "  --call CALL       Spotter callsign (default: N0CALL)\n"
      << "  --port PORT       Telnet feed port (default: 7300)\n"
      << "  --http-port PORT  LAN dashboard port (default: 8080)\n"
      << "  --no-http         Disable browser dashboard\n"
      << "  --log FILE        Enable human-readable decode log file (default: off)\n"
      << "  --diag-log FILE   Enable structured JSONL diagnostics (default: off)\n"
      << "  --verbose         Print decoded text and operational details\n"
      << "  --invert-iq       Conjugate IQ if spectrum is mirrored\n"
      << "  --ohfd            Enable parallel OHFD decoder\n"
      << "  --ohfd-binary PATH  ohfd-decode executable (default: PATH lookup)\n"
      << "  --ohfd-grid GRID    Receiver Maidenhead locator\n"
      << "  --ohfd-log FILE     Append OHFD decoder JSONL records to FILE\n"
      << "  --ohfd-dial HZ      OHFD USB dial; default follows SDR centre/hops\n"
      << "  --ohfd-directory   Opt in to reporting at https://ohfd.org\n"
      << "  --ohfd-pskreporter Opt in to reporting OHFD spots to PSKReporter\n"
      << "  --list            List SoapySDR devices and exit\n"
      << "  --help            Show this help\n\n"
      << "Examples:\n"
      << "  " << argv0 << " --mode cw --freq 14050000\n"
      << "  " << argv0 << " --mode rtty --hop-file hops.txt --dwell 45\n";
}

bool parse_options(int argc, char **argv, Options &o) {
  for (int i = 1; i < argc; ++i) {
    const std::string a(argv[i]);
    auto value = [&](const char *name) -> const char * {
      if (i + 1 >= argc) {
        std::cerr << "Missing value for " << name << "\n";
        return nullptr;
      }
      return argv[++i];
    };
    if (a == "--help" || a == "-h") { usage(argv[0]); std::exit(0); }
    else if (a == "--list") o.list_devices = true;
    else if (a == "--invert-iq") o.invert_iq = true;
    else if (a == "--no-http") o.http_enabled = false;
    else if (a == "--verbose") o.verbose = true;
    else if (a == "--ohfd") o.ohfd_binary = "ohfd-decode";
    else if (a == "--ohfd-binary") { const char *v = value("--ohfd-binary"); if (!v) return false; o.ohfd_binary = v; }
    else if (a == "--ohfd-grid") { const char *v = value("--ohfd-grid"); if (!v) return false; o.ohfd_grid = v; }
    else if (a == "--ohfd-log") { const char *v = value("--ohfd-log"); if (!v) return false; o.ohfd_log = v; }
    else if (a == "--ohfd-dial") { const char *v = value("--ohfd-dial"); if (!v || !parse_double(v, o.ohfd_dial_hz) || o.ohfd_dial_hz <= 0.0) return false; }
    else if (a == "--ohfd-directory") o.ohfd_directory = true;
    else if (a == "--ohfd-pskreporter") o.ohfd_pskreporter = true;
    else if (a == "--device") { const char *v = value("--device"); if (!v) return false; o.device = v; }
    else if (a == "--call") { const char *v = value("--call"); if (!v) return false; o.call = v; }
    else if (a == "--log") { const char *v = value("--log"); if (!v) return false; o.log = v; }
    else if (a == "--diag-log") { const char *v = value("--diag-log"); if (!v) return false; o.diag_log = v; }
    else if (a == "--hop-file") { const char *v = value("--hop-file"); if (!v) return false; o.hop_file = v; }
    else if (a == "--mode") { const char *v = value("--mode"); if (!v) return false; o.mode = v; }
    else if (a == "--freq") { const char *v = value("--freq"); if (!v || !parse_double(v, o.frequency)) return false; }
    else if (a == "--rate") { const char *v = value("--rate"); if (!v || !parse_double(v, o.rate)) return false; }
    else if (a == "--gain") { const char *v = value("--gain"); if (!v || !parse_double(v, o.gain)) return false; }
    else if (a == "--port") { const char *v = value("--port"); if (!v || !parse_uint(v, o.port)) return false; }
    else if (a == "--http-port") { const char *v = value("--http-port"); if (!v || !parse_uint(v, o.http_port)) return false; }
    else if (a == "--dwell") { const char *v = value("--dwell"); if (!v || !parse_uint(v, o.dwell_s)) return false; }
    else if (a == "--respot") { const char *v = value("--respot"); if (!v || !parse_uint(v, o.respot_s)) return false; }
    else if (a == "--min-confidence") { const char *v = value("--min-confidence"); if (!v || !parse_double(v, o.min_confidence)) return false; }
    else { std::cerr << "Unknown option: " << a << "\n"; return false; }
  }
  if ((o.ohfd_directory || o.ohfd_pskreporter) && o.ohfd_binary.empty()) o.ohfd_binary = "ohfd-decode";
  if (o.ohfd_pskreporter && (o.ohfd_grid.empty() || o.call == "N0CALL" || o.call == "n0call")) {
    std::cerr << "--ohfd-pskreporter requires a real --call and --ohfd-grid locator\\n";
    return false;
  }
  if (o.call.empty() || o.call.size() > 15 || o.frequency <= 0.0 ||
      o.min_confidence < 0.0 || o.min_confidence > 1.0) {
    std::cerr << "Invalid callsign, frequency or --min-confidence (expected 0..1)\n";
    return false;
  }
  if (o.mode != "cw" && o.mode != "CW" && o.mode != "rtty" && o.mode != "RTTY") {
    std::cerr << "--mode must be cw or rtty\n";
    return false;
  }
  std::transform(o.mode.begin(), o.mode.end(), o.mode.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const double m = o.rate / 125.0;
  if ((o.rate != 192000.0 && o.rate != 384000.0 && o.rate != 768000.0) ||
      std::fabs(m - std::round(m)) > 1e-9 || std::fmod(std::round(m), 2.0) != 0.0) {
    std::cerr << "Unsupported rate. Use 192000, 384000 or 768000 Hz.\n";
    return false;
  }
  return true;
}

bool load_hops(Options &o) {
  if (o.hop_file.empty()) return true;
  std::ifstream in(o.hop_file);
  if (!in) {
    std::cerr << "Cannot open hop file: " << o.hop_file << "\n";
    return false;
  }
  std::string line;
  unsigned line_no = 0;
  while (std::getline(in, line)) {
    ++line_no;
    const auto hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    std::istringstream row(line);
    double f = 0.0;
    if (!(row >> f)) continue;
    unsigned dwell = o.dwell_s;
    unsigned parsed = 0;
    if (row >> parsed) dwell = parsed;
    if (!std::isfinite(f) || f <= 0.0 || dwell < 5 || dwell > 65535) {
      std::cerr << "Invalid hop entry at " << o.hop_file << ':' << line_no
                << " (frequency > 0, dwell 5..65535 s required)\n";
      return false;
    }
    o.hops.push_back({f, dwell});
  }
  if (o.hops.empty()) {
    std::cerr << "Hop file contains no usable frequencies\n";
    return false;
  }
  o.frequency = o.hops.front().frequency_hz;
  return true;
}

std::string json_escape(const std::string &s) {
  std::ostringstream out;
  for (unsigned char c : s) {
    switch (c) {
      case '"': out << "\\\""; break;
      case '\\': out << "\\\\"; break;
      case '\b': out << "\\b"; break;
      case '\f': out << "\\f"; break;
      case '\n': out << "\\n"; break;
      case '\r': out << "\\r"; break;
      case '\t': out << "\\t"; break;
      default: if (c < 0x20) out << ' '; else out << static_cast<char>(c);
    }
  }
  return out.str();
}

const char *band_for(double hz);

void text_cb(double freq_hz, const char *text, gpointer user) {
  if (!text || !*text) return;
  auto *state = static_cast<MonitorState *>(user);
  state->decoded_events.fetch_add(1, std::memory_order_relaxed);
  {
    const long long hour = static_cast<long long>(std::time(nullptr) / 3600);
    const size_t slot = static_cast<size_t>((hour % 24 + 24) % 24);
    const std::string band = band_for(freq_hz);
    std::lock_guard<std::mutex> lock(state->trend_mutex);
    auto ci = state->decode_trend_counts.find(band);
    if (ci == state->decode_trend_counts.end()) ci = state->decode_trend_counts.emplace(band, std::array<uint64_t,24>{}).first;
    auto hi = state->decode_trend_hours.find(band);
    if (hi == state->decode_trend_hours.end()) hi = state->decode_trend_hours.emplace(band, std::array<long long,24>{}).first;
    if (hi->second[slot] != hour) { hi->second[slot] = hour; ci->second[slot] = 0; }
    ci->second[slot]++;
  }
  if (verbose_output) {
    std::cout << std::fixed << std::setprecision(3) << freq_hz / 1000.0
              << " kHz  " << text << '\n';
  }
}

std::string csv_field(const std::string &v) {
  std::string out = "\"";
  for (char c : v) { if (c == '\"') out += "\"\""; else out += c; }
  return out + "\"";
}


const std::array<const char *, 12> &heatmap_band_names() {
  static const std::array<const char *, 12> names{{
    "160m", "80m", "60m", "40m", "30m", "20m",
    "17m", "15m", "12m", "10m", "6m", "Other"
  }};
  return names;
}

std::string utc_date(std::time_t timestamp) {
  std::tm tm{};
  gmtime_r(&timestamp, &tm);
  char value[11]{};
  std::strftime(value, sizeof(value), "%Y-%m-%d", &tm);
  return value;
}

size_t heatmap_band_index(double freq_hz) {
  const std::string band = band_for(freq_hz);
  const auto &names = heatmap_band_names();
  for (size_t i = 0; i < names.size(); ++i)
    if (band == names[i]) return i;
  return names.size() - 1;
}

void heatmap_add_daily(HeatmapDay &day, const HistoryRecord &r) {
  const size_t band = heatmap_band_index(r.freq_hz);
  const size_t hour = static_cast<size_t>((r.timestamp / 3600) % 24);
  if (day[band][hour] < std::numeric_limits<unsigned>::max()) ++day[band][hour];
}

void heatmap_add_live(MonitorState &state, const HistoryRecord &r) {
  const long long hour = static_cast<long long>(r.timestamp / 3600);
  const long long current_hour = static_cast<long long>(std::time(nullptr) / 3600);
  if (hour < current_hour - 23 || hour > current_hour) return;
  const size_t slot = static_cast<size_t>((hour % 24 + 24) % 24);
  if (state.heatmap_hours[slot] != hour) {
    for (auto &entry : state.heatmap_counts) entry.second[slot] = 0;
    state.heatmap_hours[slot] = hour;
  }
  const std::string band = band_for(r.freq_hz);
  auto it = state.heatmap_counts.find(band);
  if (it == state.heatmap_counts.end())
    it = state.heatmap_counts.emplace(band, std::array<unsigned, 24>{}).first;
  if (it->second[slot] < std::numeric_limits<unsigned>::max()) ++it->second[slot];
}

std::string heatmap_archive_path(const MonitorState &state, const std::string &date) {
  return state.heatmap_archive_dir + "/heatmap-" + date + ".jpg";
}

bool heatmap_day_has_data(const HeatmapDay &day) {
  for (const auto &band : day)
    for (unsigned value : band) if (value) return true;
  return false;
}

bool write_heatmap_jpeg(const std::string &path, const std::string &date,
                        const HeatmapDay &counts) {
  // Mirror the dashboard's #heatmap table: same dark section, band palette,
  // per-band opacity scaling, 24 UTC columns and the same compact typography.
  constexpr int width = 1450, height = 590;
  constexpr double bg_r = 13.0 / 255.0, bg_g = 19.0 / 255.0, bg_b = 27.0 / 255.0;
  constexpr double panel_r = 21.0 / 255.0, panel_g = 31.0 / 255.0, panel_b = 43.0 / 255.0;
  constexpr double border_r = 38.0 / 255.0, border_g = 54.0 / 255.0, border_b = 72.0 / 255.0;
  struct BandStyle { const char *name; const char *hex; size_t index; };
  const std::array<BandStyle, 12> styles{{
    {"160m", "#b59cff", 0}, {"80m", "#72a7ff", 1},
    {"60m", "#55d6d0", 2}, {"40m", "#69d391", 3},
    {"30m", "#b5d86b", 4}, {"20m", "#e5d36b", 5},
    {"17m", "#f0ad62", 6}, {"15m", "#f07878", 7},
    {"12m", "#ed8ac8", 8}, {"10m", "#d18aff", 9},
    {"6m", "#a7a5ff", 10}, {"Other", "#9aa8b8", 11}
  }};
  std::vector<BandStyle> visible;
  for (const auto &style : styles) {
    bool active = false;
    for (unsigned v : counts[style.index]) if (v) { active = true; break; }
    if (active) visible.push_back(style);
  }
  std::sort(visible.begin(), visible.end(), [](const BandStyle &a, const BandStyle &b) {
    return std::string(a.name) < std::string(b.name);
  });

  cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return false;
  }
  cairo_t *cr = cairo_create(surface);
  cairo_set_source_rgb(cr, bg_r, bg_g, bg_b);
  cairo_paint(cr);

  // Dashboard section card.
  cairo_set_source_rgb(cr, panel_r, panel_g, panel_b);
  cairo_rectangle(cr, 16, 16, width - 32, height - 32);
  cairo_fill_preserve(cr);
  cairo_set_source_rgb(cr, border_r, border_g, border_b);
  cairo_set_line_width(cr, 1);
  cairo_stroke(cr);

  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_source_rgb(cr, 232.0 / 255.0, 238.0 / 255.0, 246.0 / 255.0);
  cairo_set_font_size(cr, 20);
  cairo_move_to(cr, 36, 54);
  cairo_show_text(cr, "Activity heatmap · band × UTC hour");

  cairo_set_source_rgb(cr, 145.0 / 255.0, 161.0 / 255.0, 180.0 / 255.0);
  cairo_set_font_size(cr, 12);
  const std::string subtitle = "Snapshot " + date + " · 23:59 UTC";
  cairo_move_to(cr, 36, 78);
  cairo_show_text(cr, subtitle.c_str());

  constexpr double left = 30, table_top = 96, band_width = 92;
  constexpr double row_height = 34, table_width = width - 60;
  const double hour_width = (table_width - band_width) / 24.0;
  cairo_set_font_size(cr, 11);
  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);

  // Column headings, styled like the dashboard's table header.
  cairo_set_source_rgb(cr, 145.0 / 255.0, 161.0 / 255.0, 180.0 / 255.0);
  cairo_move_to(cr, left + 9, table_top + 22);
  cairo_show_text(cr, "BAND");
  for (int h = 0; h < 24; ++h) {
    char label[3]{};
    std::snprintf(label, sizeof(label), "%02d", h);
    cairo_move_to(cr, left + band_width + h * hour_width + 9, table_top + 22);
    cairo_show_text(cr, label);
  }
  cairo_set_source_rgb(cr, border_r, border_g, border_b);
  cairo_set_line_width(cr, 1);
  cairo_move_to(cr, left, table_top + row_height);
  cairo_line_to(cr, left + table_width, table_top + row_height);
  cairo_stroke(cr);

  for (size_t row = 0; row < visible.size(); ++row) {
    const auto &style = visible[row];
    const double y = table_top + row_height * (row + 1);
    unsigned maximum = 1;
    for (unsigned v : counts[style.index]) maximum = std::max(maximum, v);
    const unsigned rv = static_cast<unsigned>(std::stoul(std::string(style.hex + 1, 2), nullptr, 16));
    const unsigned gv = static_cast<unsigned>(std::stoul(std::string(style.hex + 3, 2), nullptr, 16));
    const unsigned bv = static_cast<unsigned>(std::stoul(std::string(style.hex + 5, 2), nullptr, 16));

    cairo_set_source_rgb(cr, rv / 255.0, gv / 255.0, bv / 255.0);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 13);
    cairo_move_to(cr, left + 9, y + 22);
    cairo_show_text(cr, style.name);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    for (int h = 0; h < 24; ++h) {
      const double opacity = 0.08 + 0.82 * static_cast<double>(counts[style.index][h]) /
                                       static_cast<double>(maximum);
      cairo_set_source_rgba(cr, rv / 255.0, gv / 255.0, bv / 255.0, opacity);
      cairo_rectangle(cr, left + band_width + h * hour_width + 1, y + 1,
                      hour_width - 2, row_height - 2);
      cairo_fill(cr);
    }
    cairo_set_source_rgb(cr, border_r, border_g, border_b);
    cairo_move_to(cr, left, y + row_height);
    cairo_line_to(cr, left + table_width, y + row_height);
    cairo_stroke(cr);
  }

  cairo_destroy(cr);
  cairo_surface_flush(surface);

  GdkPixbuf *pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width, height);
  if (!pixbuf) { cairo_surface_destroy(surface); return false; }
  const unsigned char *src = cairo_image_surface_get_data(surface);
  const int stride = cairo_image_surface_get_stride(surface);
  unsigned char *dst = gdk_pixbuf_get_pixels(pixbuf);
  const int dst_stride = gdk_pixbuf_get_rowstride(pixbuf);
  for (int y = 0; y < height; ++y) {
    const uint32_t *in = reinterpret_cast<const uint32_t *>(src + y * stride);
    unsigned char *out = dst + y * dst_stride;
    for (int x = 0; x < width; ++x) {
      out[x * 3] = static_cast<unsigned char>((in[x] >> 16) & 0xff);
      out[x * 3 + 1] = static_cast<unsigned char>((in[x] >> 8) & 0xff);
      out[x * 3 + 2] = static_cast<unsigned char>(in[x] & 0xff);
    }
  }
  GError *error = nullptr;
  const gboolean saved = gdk_pixbuf_save(pixbuf, path.c_str(), "jpeg", &error,
                                          "quality", "92", nullptr);
  if (!saved && error) {
    std::cerr << "Heatmap archive " << path << ": " << error->message << "\n";
    g_error_free(error);
  }
  g_object_unref(pixbuf);
  cairo_surface_destroy(surface);
  return saved != FALSE;
}

void history_load(MonitorState &state) {
  if (state.history_path.empty()) return;
  const std::string today = utc_date(std::time(nullptr));
  state.daily_heatmap_date = today;
  // Bump this when the dashboard-matched renderer changes. On the first
  // startup after an upgrade, regenerate existing dated JPGs from the CSV.
  const std::string renderer_marker = state.heatmap_archive_dir + "/renderer-version";
  std::ifstream marker_in(renderer_marker);
  std::string renderer_version;
  std::getline(marker_in, renderer_version);
  const bool refresh_archives = renderer_version != "2";
  std::map<std::string, HeatmapDay> missing_days;
  bool archive_writes_ok = true;
  std::ifstream in(state.history_path);
  std::string line;
  std::getline(in, line); // header
  while (std::getline(in, line)) {
    std::istringstream row(line);
    HistoryRecord r; int cq = 0;
    char comma;
    if (!(row >> r.timestamp >> comma)) continue;
    auto read_quoted = [&](std::string &v) {
      char c; if (!row.get(c) || c != '"') return false;
      while (row.get(c)) { if (c == '"') { if (row.peek() == '"') { row.get(c); v += '"'; } else break; } else v += c; }
      return true;
    };
    if (!read_quoted(r.call) || !(row >> comma) || !read_quoted(r.mode)) continue;
    if (!(row >> comma >> r.freq_hz >> comma >> r.speed >> comma >> r.snr_db >> comma >> r.score >> comma >> cq >> comma >> r.reports)) continue;
    r.cq = cq != 0;
    state.history.push_back(r);
    if (state.history.size() > 20000) state.history.pop_front();
    heatmap_add_live(state, r);
    const std::string day = utc_date(r.timestamp);
    if (day == today) heatmap_add_daily(state.daily_heatmap, r);
    else if (day < today) {
      const std::string archive = heatmap_archive_path(state, day);
      std::error_code ec;
      if (refresh_archives || (!std::filesystem::exists(archive, ec) && !ec))
        heatmap_add_daily(missing_days[day], r);
    }
  }
  for (const auto &entry : missing_days) {
    const std::string path = heatmap_archive_path(state, entry.first);
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) { archive_writes_ok = false; continue; }
    if ((refresh_archives || !exists) &&
        !write_heatmap_jpeg(path, entry.first, entry.second))
      archive_writes_ok = false;
  }
  if (refresh_archives && archive_writes_ok) {
    std::ofstream marker_out(renderer_marker, std::ios::trunc);
    if (marker_out) marker_out << "2\n";
  }
}

void history_append(MonitorState &state, const SkimStation &station) {
  const unsigned previous = state.persisted_reports[station.call];
  if (station.reports <= previous) return;
  HistoryRecord r;
  r.timestamp = std::time(nullptr); r.call = station.call; r.mode = station.mode;
  r.freq_hz = station.freq_hz; r.speed = station.speed; r.snr_db = station.snr_db;
  r.score = station.score; r.cq = station.cq; r.reports = station.reports;
  state.persisted_reports[r.call] = r.reports;
  {
    std::lock_guard<std::mutex> lock(state.history_mutex);
    state.history.push_back(r);
    while (state.history.size() > 20000) state.history.pop_front();
    heatmap_add_live(state, r);
    const std::string day = utc_date(r.timestamp);
    if (state.daily_heatmap_date.empty()) state.daily_heatmap_date = day;
    if (day > state.daily_heatmap_date) {
      if (heatmap_day_has_data(state.daily_heatmap))
        state.pending_heatmap_archives.emplace_back(state.daily_heatmap_date, state.daily_heatmap);
      state.daily_heatmap = HeatmapDay{};
      state.daily_heatmap_date = day;
    }
    if (day == state.daily_heatmap_date) heatmap_add_daily(state.daily_heatmap, r);
    std::ofstream out(state.history_path, std::ios::app);
    if (out) out << r.timestamp << ',' << csv_field(r.call) << ',' << csv_field(r.mode)
      << ',' << std::fixed << std::setprecision(1) << r.freq_hz << ',' << r.speed
      << ',' << r.snr_db << ',' << r.score << ',' << (r.cq ? 1 : 0) << ',' << r.reports << '\n';
  }
}

const char *band_for(double hz) {
  const double khz = hz / 1000.0;
  if (khz >= 1800 && khz <= 2000) return "160m";
  if (khz >= 3500 && khz <= 4000) return "80m";
  if (khz >= 5250 && khz <= 5450) return "60m";
  if (khz >= 7000 && khz <= 7300) return "40m";
  if (khz >= 10100 && khz <= 10150) return "30m";
  if (khz >= 14000 && khz <= 14350) return "20m";
  if (khz >= 18068 && khz <= 18168) return "17m";
  if (khz >= 21000 && khz <= 21450) return "15m";
  if (khz >= 24890 && khz <= 24990) return "12m";
  if (khz >= 28000 && khz <= 29700) return "10m";
  if (khz >= 50000 && khz <= 54000) return "6m";
  return "Other";
}

std::string system_metrics_json() {
  static unsigned long long prev_idle = 0, prev_total = 0;
  static double cpu_pct = 0;
  unsigned long long user=0,nice=0,system=0,idle=0,iowait=0,irq=0,softirq=0,steal=0;
  { std::ifstream f("/proc/stat"); std::string label; f >> label >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal; }
  const unsigned long long total = user+nice+system+idle+iowait+irq+softirq+steal;
  const unsigned long long idle_all = idle+iowait;
  if (prev_total && total > prev_total) cpu_pct = 100.0 * (1.0 - double(idle_all-prev_idle)/double(total-prev_total));
  prev_total=total; prev_idle=idle_all;
  unsigned long long mem_total=0, mem_available=0;
  { std::ifstream f("/proc/meminfo"); std::string k,u; unsigned long long v; while(f>>k>>v>>u) { if(k=="MemTotal:") mem_total=v; else if(k=="MemAvailable:") mem_available=v; } }
  double temp=0; { std::ifstream f("/sys/class/thermal/thermal_zone0/temp"); if(f) { f>>temp; temp/=1000.0; } }
  double uptime_s=0; { std::ifstream f("/proc/uptime"); f>>uptime_s; }
  const double skimmer_uptime_s = std::chrono::duration<double>(std::chrono::steady_clock::now()-process_start).count();
  std::error_code fs_error;
  const auto disk = std::filesystem::space("/", fs_error);
  const uint64_t disk_total = fs_error ? 0 : disk.capacity;
  const uint64_t disk_available = fs_error ? 0 : disk.available;
  const uint64_t disk_used = disk_total > disk_available ? disk_total-disk_available : 0;
  const double disk_pct = disk_total ? 100.0*double(disk_used)/double(disk_total) : 0.0;
  std::ostringstream o;
  o << "{\"cpu_pct\":" << std::fixed << std::setprecision(1) << cpu_pct
    << ",\"mem_total_kb\":" << mem_total << ",\"mem_used_kb\":" << (mem_total>mem_available?mem_total-mem_available:0)
    << ",\"temp_c\":" << temp
    << ",\"disk_total_bytes\":" << disk_total << ",\"disk_used_bytes\":" << disk_used
    << ",\"disk_available_bytes\":" << disk_available << ",\"disk_pct\":" << disk_pct
    << ",\"uptime_s\":" << uptime_s << ",\"skimmer_uptime_s\":" << skimmer_uptime_s << '}';
  return o.str();
}

void station_cb(const SkimStation *station, gpointer user) {
  if (!station || !station->call[0]) return;
  auto *state = static_cast<MonitorState *>(user);
  { std::lock_guard<std::mutex> lock(state->mutex); state->stations[station->call] = *station; }
  history_append(*state, *station);
}

void station_gone_cb(const SkimStation *station, gpointer user) {
  if (!station || !station->call[0]) return;
  auto *state = static_cast<MonitorState *>(user);
  { std::lock_guard<std::mutex> lock(state->mutex); state->stations.erase(station->call); }
  state->persisted_reports.erase(station->call);
}

void print_devices() {
  const auto devices = SoapySDR::Device::enumerate();
  if (devices.empty()) { std::cout << "No SoapySDR devices found.\n"; return; }
  for (const auto &d : devices) {
    for (const auto &kv : d) std::cout << kv.first << " = " << kv.second << "\n";
    std::cout << "---\n";
  }
}

const char *dashboard_html = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Skimmer monitor</title><style>
:root{color-scheme:dark;font:14px system-ui;background:#0d131b;color:#e8eef6}*{box-sizing:border-box}body{max-width:1450px;margin:22px auto;padding:0 16px}
header{display:flex;align-items:end;justify-content:space-between;gap:12px;flex-wrap:wrap;margin-bottom:16px}h1{font-size:23px;margin:0}.sub,.muted{color:#91a1b4}.sub{font-size:12px;margin-top:4px}.pill{border:1px solid #34516a;border-radius:20px;padding:5px 10px;color:#9bd8b2;font-size:12px}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:9px}.card,section{background:#151f2b;border:1px solid #263648;border-radius:9px}.card{padding:12px}.k{color:#91a1b4;font-size:11px;text-transform:uppercase;letter-spacing:.07em}.v{font-size:21px;font-weight:650;margin-top:6px;overflow-wrap:anywhere}
section{margin-top:14px;padding:14px}h2{font-size:15px;margin:0 0 11px}.tablewrap{overflow:auto}table{border-collapse:collapse;width:100%;min-width:720px;font-size:13px}th,td{text-align:left;padding:8px 9px;border-bottom:1px solid #263648;white-space:nowrap}th{color:#91a1b4;font-size:11px;text-transform:uppercase;position:sticky;top:0;background:#151f2b}tr:last-child td{border-bottom:0}.call{font-weight:700;color:#9bd8ff}.state{color:#9bd8b2}.toolbar{display:flex;justify-content:space-between;gap:10px;align-items:center;margin-bottom:8px;flex-wrap:wrap}input{background:#0d131b;border:1px solid #34485d;border-radius:6px;padding:7px 9px;color:#e8eef6;min-width:190px}button{background:#23374a;border:1px solid #38536c;color:#e8eef6;padding:7px 10px;border-radius:6px;cursor:pointer}button:hover{background:#2c465d}.chart{width:100%;height:180px;background:#0d131b;border-radius:6px}.heat{display:grid;grid-template-columns:repeat(24,minmax(8px,1fr));gap:3px}.heat i{display:block;height:16px;border-radius:2px;background:#263648}.split{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:12px}.small{font-size:12px;color:#91a1b4}.controls{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:12px}.control{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:10px;background:#0d131b;border:1px solid #263648;border-radius:7px}.control b{display:block;margin-bottom:3px}.range{display:flex;align-items:center;gap:8px}.range input{min-width:120px;width:180px;padding:0}.range output{min-width:38px;text-align:right;font-weight:650}.band-tag{display:inline-block;padding:3px 8px;border-radius:12px;font-size:11px;font-weight:700;color:#101820;background:var(--band-color)}.band-name{font-weight:700;color:var(--band-color)}.footer{font-size:11px;color:#78899d;margin:13px 2px}
@media(max-width:600px){body{margin:12px auto;padding:0 10px}.v{font-size:18px}section{padding:10px}}
</style></head><body>
<header><div><h1>Skimmer monitor</h1><div class="sub">SDRplay · SoapySDR · live receiver status</div></div><div class="pill" id="connection">Connecting…</div></header>
<div class="grid">
<div class="card"><div class="k">Mode</div><div class="v" id="mode">—</div></div><div class="card"><div class="k">RF centre</div><div class="v" id="freq">—</div></div>
<div class="card"><div class="k">IQ rate</div><div class="v" id="rate">—</div></div><div class="card"><div class="k">Hopping</div><div class="v" id="hop">—</div></div>
<div class="card"><div class="k">IQ samples</div><div class="v" id="samples">—</div></div><div class="card"><div class="k">Decoded events</div><div class="v" id="decoded">—</div></div>
<div class="card"><div class="k">Tracked stations</div><div class="v" id="stationCount">—</div></div><div class="card"><div class="k">RBN spots queued</div><div class="v" id="spots">—</div></div>
<div class="card"><div class="k">Telnet clients / lines</div><div class="v" id="clients">—</div></div><div class="card"><div class="k">IQ overflows</div><div class="v" id="overflows">—</div></div>
<div class="card"><div class="k">Retunes</div><div class="v" id="retunes">—</div></div><div class="card"><div class="k">RBN re-spot</div><div class="v" id="respot">—</div></div>
</div>
<section><div class="toolbar"><h2>Receiver controls</h2><div class="small">Changes apply live; decoder/DSP settings are unchanged.</div></div><div class="controls"><div class="control"><div><b>Band hopping</b><span class="small" id="hopHelp">Requires a configured hop file</span></div><button id="hopToggle" disabled>Unavailable</button></div><div class="control"><div><b>Minimum confidence</b><span class="small">Publication gate · 0% disables the gate</span></div><div class="range"><input id="confidence" type="range" min="0" max="100" step="1" value="85"><output id="confidenceValue">85%</output><button id="applyConfidence">Apply</button></div></div></div></section>
<section><div class="toolbar"><h2>Live signals</h2><input id="filter" type="search" placeholder="Filter callsign or mode…" autocomplete="off"></div><div class="tablewrap"><table><thead><tr><th>Callsign</th><th>Band</th><th>Frequency</th><th>Mode</th><th>Speed</th><th>SNR</th><th>Score</th><th>Reports</th><th>State</th><th>Last heard</th></tr></thead><tbody id="signals"><tr><td colspan="10" class="muted">Waiting for decoded stations…</td></tr></tbody></table></div></section>
<div class="split">
<section><h2>Band activity</h2><div id="bands" class="tablewrap muted">Waiting for activity…</div></section>
<section><h2>System monitor</h2><div class="grid"><div class="card"><div class="k">CPU</div><div class="v" id="cpu">—</div></div><div class="card"><div class="k">RAM</div><div class="v" id="ram">—</div></div><div class="card"><div class="k">Temperature</div><div class="v" id="temp">—</div></div><div class="card"><div class="k">Disk used</div><div class="v" id="disk">—</div><div class="small" id="diskDetail">—</div></div><div class="card"><div class="k">System uptime</div><div class="v" id="uptime">—</div></div><div class="card"><div class="k">Skimmer uptime</div><div class="v" id="skimmerUptime">—</div></div><div class="card"><div class="k">Engine IQ drops</div><div class="v" id="engineDrops">—</div></div></div></section>
</div>
<section><div class="toolbar"><h2>Solar & geomagnetic conditions</h2><div class="small" id="solarUpdated">Waiting for solar data…</div></div><div class="grid"><div class="card"><div class="k">Solar Flux Index</div><div class="v" id="sfi">—</div></div><div class="card"><div class="k">Sunspots</div><div class="v" id="sunspots">—</div></div><div class="card"><div class="k">A-index</div><div class="v" id="aIndex">—</div></div><div class="card"><div class="k">K-index</div><div class="v" id="kIndex">—</div></div><div class="card"><div class="k">X-ray</div><div class="v" id="xray">—</div></div></div><div class="small" style="margin-top:8px">Data source: HamQSL solar XML · refreshed periodically · unavailable values are shown as —</div></section>
<section><h2>Decoded text events by band · current run / rolling 24-hour window</h2><div id="trendLegend" class="small" style="display:flex;gap:12px;flex-wrap:wrap;margin-bottom:8px"></div><canvas id="trend" class="chart" width="1200" height="180"></canvas></section>
<section><h2>Activity heatmap · band × UTC hour</h2><div id="heatmap" class="tablewrap muted">Collecting history…</div></section>
<section><div class="toolbar"><h2>Persistent history</h2><div><a href="/export.csv" style="color:#9bd8ff;margin-right:12px">Export CSV</a><a href="/export.adi" style="color:#9bd8ff;margin-right:14px">Export ADIF</a><button id="clearHistory" style="border-color:#8b4b4b">Clear history</button></div></div><div class="small" id="historyCount">—</div><div class="tablewrap"><table><thead><tr><th>UTC time</th><th>Callsign</th><th>Band</th><th>Frequency</th><th>Mode</th><th>Speed</th><th>SNR</th></tr></thead><tbody id="historyRows"><tr><td colspan="7" class="muted">No history yet</td></tr></tbody></table></div></section>
<div class="footer">LAN monitor · live controls · refresh every 3 seconds. Do not expose this port directly to the Internet.</div>
<script>
const $=id=>document.getElementById(id),fmt=n=>Number(n||0).toLocaleString(),age=s=>s<5?'now':s<60?Math.round(s)+'s':Math.round(s/60)+'m',duration=s=>{s=Math.max(0,Math.floor(Number(s)||0));const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return d?`${d}d ${h}h`:h?`${h}h ${m}m`:`${m}m`},bytes=n=>{const g=Number(n||0)/1073741824;return g>=1?g.toFixed(1)+' GB':(Number(n||0)/1048576).toFixed(0)+' MB'};let latest=[];
function esc(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]))}
const bandColors={'160m':'#b59cff','80m':'#72a7ff','60m':'#55d6d0','40m':'#69d391','30m':'#b5d86b','20m':'#e5d36b','17m':'#f0ad62','15m':'#f07878','12m':'#ed8ac8','10m':'#d18aff','6m':'#a7a5ff','Other':'#9aa8b8'};
function bandFor(hz){const k=hz/1000;return k>=1800&&k<=2000?'160m':k>=3500&&k<=4000?'80m':k>=5250&&k<=5450?'60m':k>=7000&&k<=7300?'40m':k>=10100&&k<=10150?'30m':k>=14000&&k<=14350?'20m':k>=18068&&k<=18168?'17m':k>=21000&&k<=21450?'15m':k>=24890&&k<=24990?'12m':k>=28000&&k<=29700?'10m':k>=50000&&k<=54000?'6m':'Other'}
function bandTag(b){return `<span class="band-tag" style="--band-color:${bandColors[b]||bandColors.Other}">${esc(b)}</span>`}
function renderSignals(){const q=$('filter').value.trim().toUpperCase();const rows=latest.filter(s=>!q||s.call.toUpperCase().includes(q)||s.mode.toUpperCase().includes(q));$('signals').innerHTML=rows.length?rows.map(s=>{const b=bandFor(s.freq_hz);return `<tr><td class="call">${esc(s.call)}</td><td>${bandTag(b)}</td><td>${(s.freq_hz/1000).toFixed(3)} kHz</td><td>${esc(s.mode)}</td><td>${s.speed>0?s.speed.toFixed(1):'—'}</td><td>${s.snr_db.toFixed(1)} dB</td><td>${(s.score*100).toFixed(0)}%</td><td>${s.reports}</td><td class="state">${s.cq?'CQ / calling':'S&P / response'}</td><td>${age(s.age_s)}</td></tr>`}).join(''):'<tr><td colspan="10" class="muted">No matching stations</td></tr>'}

function drawTrend(series){const c=$('trend'),x=c.getContext('2d'),w=c.width,h=c.height;x.clearRect(0,0,w,h);x.strokeStyle='#263648';x.lineWidth=1;for(let i=0;i<5;i++){let y=10+i*(h-25)/4;x.beginPath();x.moveTo(35,y);x.lineTo(w-8,y);x.stroke()}const bands=Object.keys(series||{}).filter(b=>(series[b]||[]).some(v=>v>0));const max=Math.max(1,...bands.flatMap(b=>series[b]));$('trendLegend').innerHTML=bands.map(b=>`<span style="color:${bandColors[b]||bandColors.Other}">● ${esc(b)}</span>`).join('')||'No activity recorded in this period';for(const b of bands){const a=series[b]||[];x.beginPath();a.forEach((v,i)=>{const px=35+i*(w-48)/Math.max(1,a.length-1),py=h-15-(v/max)*(h-30);i?x.lineTo(px,py):x.moveTo(px,py)});x.strokeStyle=bandColors[b]||bandColors.Other;x.lineWidth=2;x.stroke()}x.fillStyle='#91a1b4';x.font='11px system-ui';x.fillText('24h ago',35,h-2);x.fillText('now',w-40,h-2)}
function renderHeat(m){const bands=Object.keys(m),hours=Array.from({length:24},(_,i)=>i);let html='<table style="min-width:800px"><thead><tr><th>Band</th>'+hours.map(h=>`<th>${String(h).padStart(2,'0')}</th>`).join('')+'</tr></thead><tbody>';for(const b of bands){const vals=m[b]||[];const mx=Math.max(1,...vals),hex=bandColors[b]||bandColors.Other;const rgb=hex.match(/[a-f0-9]{2}/gi).map(x=>parseInt(x,16));html+=`<tr><td><span class="band-name" style="color:${hex}">${esc(b)}</span></td>`+hours.map(h=>{const v=vals[h]||0,op=.08+.82*v/mx;return `<td title="${v} reports" style="background:rgba(${rgb.join(',')},${op.toFixed(2)});min-width:18px">&nbsp;</td>`}).join('')+'</tr>'} $('heatmap').innerHTML=html+'</tbody></table>'}
async function refresh(){try{const r=await fetch('/api/status',{cache:'no-store'});if(!r.ok)throw Error(r.status);const d=await r.json();$('connection').textContent='Receiver online';$('connection').style.color='#9bd8b2';$('mode').textContent=d.mode;$('freq').textContent=(d.frequency_hz/1e6).toFixed(6)+' MHz';$('rate').textContent=(d.sample_rate/1000).toFixed(0)+' kS/s';$('hop').textContent=d.hopping?`${d.hop_index+1}/${d.hop_count} · ${d.next_hop_s.toFixed(0)} s`:'Off';$('hopToggle').disabled=d.hop_count===0;$('hopToggle').textContent=d.hop_count===0?'Unavailable':(d.hopping?'Disable hopping':'Enable hopping');$('hopHelp').textContent=d.hop_count===0?'Start with --hop-file to configure frequencies':`${d.hop_count} frequencies · dwell ${d.dwell_s}s`;if(document.activeElement!==$('confidence'))$('confidence').value=Math.round(d.min_confidence*100);$('confidenceValue').textContent=Math.round(d.min_confidence*100)+'%';$('samples').textContent=fmt(d.iq_samples);$('decoded').textContent=fmt(d.decoded_events);$('stationCount').textContent=fmt(d.stations.length);$('spots').textContent=fmt(d.rbn_spots_queued);$('respot').textContent=d.respot_s+' s';$('clients').textContent=`${d.telnet_clients} / ${fmt(d.telnet_lines_written)}`;$('overflows').textContent=fmt(d.iq_overflows);$('retunes').textContent=fmt(d.retunes);latest=d.stations;renderSignals();$('bands').innerHTML='<table><thead><tr><th>Band</th><th>Stations</th></tr></thead><tbody>'+Object.entries(d.band_activity).map(([b,n])=>`<tr><td>${bandTag(b)}</td><td>${n}</td></tr>`).join('')+'</tbody></table>';drawTrend(d.decode_trend_by_band);renderHeat(d.heatmap);$('historyCount').textContent=`${fmt(d.history_count)} records loaded in dashboard · ${fmt(d.history_unique_count)} unique callsigns/band/mode shown · full file retained for export`;  $('historyRows').innerHTML=d.history.map(v=>`<tr><td>${new Date(v.timestamp*1000).toISOString().replace('T',' ').slice(0,19)}</td><td class="call">${esc(v.call)}</td><td>${bandTag(v.band)}</td><td>${(v.freq_hz/1000).toFixed(3)} kHz</td><td>${esc(v.mode)}</td><td>${Number(v.speed).toFixed(1)}</td><td>${Number(v.snr_db).toFixed(1)} dB</td></tr>`).join('')||'<tr><td colspan="7" class="muted">No history yet</td></tr>';$('cpu').textContent=d.system.cpu_pct.toFixed(1)+'%';$('ram').textContent=(d.system.mem_used_kb/1024).toFixed(0)+' / '+(d.system.mem_total_kb/1024).toFixed(0)+' MB';$('temp').textContent=d.system.temp_c>0?d.system.temp_c.toFixed(1)+' °C':'n/a';$('disk').textContent=bytes(d.system.disk_used_bytes)+' / '+bytes(d.system.disk_total_bytes);$('diskDetail').textContent=d.system.disk_pct.toFixed(1)+'% used · '+bytes(d.system.disk_available_bytes)+' free';$('uptime').textContent=duration(d.system.uptime_s);$('skimmerUptime').textContent=duration(d.system.skimmer_uptime_s);$('engineDrops').textContent=fmt(d.engine_dropped_blocks);$('sfi').textContent=d.solar.available?Math.round(d.solar.solar_flux):'—';$('sunspots').textContent=d.solar.available?Math.round(d.solar.sunspots):'—';$('aIndex').textContent=d.solar.available?Math.round(d.solar.a_index):'—';$('kIndex').textContent=d.solar.available?d.solar.k_index.toFixed(1):'—';$('xray').textContent=d.solar.available?d.solar.xray:'—';$('solarUpdated').textContent=d.solar.available?'Updated '+new Date(d.solar.updated*1000).toLocaleString():'Solar feed unavailable / waiting' }catch(e){$('connection').textContent='API unavailable';$('connection').style.color='#f0a0a0'}}
async function sendControl(data){const body=new URLSearchParams(data);const r=await fetch('/api/control',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error('control failed');const result=await r.json();if(!result.ok)throw Error(result.error||'control failed');await refresh()}
$('hopToggle').addEventListener('click',()=>sendControl({action:$('hopToggle').textContent==='Enable hopping'?'hop_on':'hop_off'}).catch(()=>{}));
$('confidence').addEventListener('input',()=>{$('confidenceValue').textContent=$('confidence').value+'%'});
$('applyConfidence').addEventListener('click',()=>sendControl({confidence:(Number($('confidence').value)/100).toFixed(2)}).catch(()=>{}));
$('clearHistory').addEventListener('click',()=>{if(confirm('Delete the persistent history file and clear the dashboard history? CSV and ADIF exports will contain only new records afterwards.'))sendControl({action:'clear_history'}).catch(()=>alert('Could not clear history'));});
$('filter').addEventListener('input',renderSignals);refresh();setInterval(refresh,3000);
</script></body></html>)HTML";

class MonitorServer {
 public:
  MonitorServer(MonitorState &state, SkimRbnFeed *feed, SkimPipeline *pipeline)
      : state_(state), feed_(feed), pipeline_(pipeline) {}
  ~MonitorServer() { stop(); }
  bool start(unsigned port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { std::cerr << "HTTP monitor socket: " << std::strerror(errno) << "\n"; return false; }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0 || ::listen(fd, 8) < 0) {
      std::cerr << "HTTP monitor bind/listen 0.0.0.0:" << port << ": " << std::strerror(errno) << "\n";
      ::close(fd);
      return false;
    }
    sockaddr_in actual{};
    socklen_t len = sizeof(actual);
    if (getsockname(fd, reinterpret_cast<sockaddr *>(&actual), &len) == 0)
      port_ = ntohs(actual.sin_port);
    fd_.store(fd);
    running_.store(true);
    thread_ = std::thread(&MonitorServer::serve, this);
    solar_thread_ = std::thread(&MonitorServer::solar_worker, this);
    heatmap_thread_ = std::thread(&MonitorServer::heatmap_worker, this);
    return true;
  }
  void stop() {
    running_.store(false);
    solar_cv_.notify_all();
    heatmap_cv_.notify_all();
    const int fd = fd_.exchange(-1);
    if (fd >= 0) { ::shutdown(fd, SHUT_RDWR); ::close(fd); }
    if (thread_.joinable()) thread_.join();
    if (solar_thread_.joinable()) solar_thread_.join();
    if (heatmap_thread_.joinable()) heatmap_thread_.join();
  }
  unsigned port() const { return port_; }
 private:
  static bool send_all(int fd, const std::string &s) {
    size_t off = 0;
    while (off < s.size()) {
      const ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
      if (n <= 0) return false;
      off += static_cast<size_t>(n);
    }
    return true;
  }
  static size_t curl_write(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *out = static_cast<std::string *>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
  }
  static std::string xml_value(const std::string &xml, const std::string &tag) {
    const std::regex re("<" + tag + R"(>\s*([^<]*)\s*</)" + tag + ">");
    std::smatch m;
    return std::regex_search(xml, m, re) ? m[1].str() : std::string();
  }
  static double xml_number(const std::string &xml, const std::string &tag) {
    const std::string value=xml_value(xml,tag);
    if(value.empty()) return 0.0;
    char *end=nullptr; const double n=std::strtod(value.c_str(),&end);
    return end && *end=='\0' && std::isfinite(n) ? n : 0.0;
  }
  void heatmap_worker() {
    while (running_.load()) {
      const std::string today = utc_date(std::time(nullptr));
      std::string archive_date;
      HeatmapDay archive_counts{};
      bool have_archive = false;
      {
        std::lock_guard<std::mutex> lock(state_.history_mutex);
        if (state_.daily_heatmap_date.empty()) state_.daily_heatmap_date = today;
        else if (today > state_.daily_heatmap_date) {
          state_.pending_heatmap_archives.emplace_back(state_.daily_heatmap_date, state_.daily_heatmap);
          state_.daily_heatmap = HeatmapDay{};
          state_.daily_heatmap_date = today;
        }
        if (!state_.pending_heatmap_archives.empty()) {
          archive_date = state_.pending_heatmap_archives.front().first;
          archive_counts = state_.pending_heatmap_archives.front().second;
          have_archive = true;
        }
      }
      if (have_archive) {
        const std::string path = heatmap_archive_path(state_, archive_date);
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        const bool saved = !ec && (exists || write_heatmap_jpeg(path, archive_date, archive_counts));
        if (saved) {
          std::lock_guard<std::mutex> lock(state_.history_mutex);
          if (!state_.pending_heatmap_archives.empty() &&
              state_.pending_heatmap_archives.front().first == archive_date)
            state_.pending_heatmap_archives.pop_front();
        }
      }
      std::unique_lock<std::mutex> wait_lock(heatmap_wait_mutex_);
      heatmap_cv_.wait_for(wait_lock, std::chrono::minutes(1),
                           [this] { return !running_.load(); });
    }
  }

  void solar_worker() {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    while(running_.load()) {
      std::string xml;
      CURL *curl=curl_easy_init();
      if(curl) {
        curl_easy_setopt(curl,CURLOPT_URL,"https://www.hamqsl.com/solarxml.php");
        curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,&MonitorServer::curl_write);
        curl_easy_setopt(curl,CURLOPT_WRITEDATA,&xml);
        curl_easy_setopt(curl,CURLOPT_USERAGENT,"skimmer-for-linux/1.0");
        curl_easy_setopt(curl,CURLOPT_CONNECTTIMEOUT,5L);
        curl_easy_setopt(curl,CURLOPT_TIMEOUT,10L);
        curl_easy_setopt(curl,CURLOPT_FOLLOWLOCATION,1L);
        curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L);
        const CURLcode rc=curl_easy_perform(curl);
        long response=0; curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&response);
        if(rc==CURLE_OK && response>=200 && response<300 && !xml.empty()) {
          SolarSnapshot snap;
          snap.solar_flux=xml_number(xml,"solarflux"); snap.a_index=xml_number(xml,"aindex");
          snap.k_index=xml_number(xml,"kindex"); snap.sunspots=xml_number(xml,"sunspots");
          snap.xray=xml_value(xml,"xray"); snap.updated=std::time(nullptr);
          snap.available=snap.solar_flux>0 || !snap.xray.empty();
          if(snap.available) { std::lock_guard<std::mutex> lock(state_.solar_mutex); state_.solar=snap; }
        }
        curl_easy_cleanup(curl);
      }
      std::unique_lock<std::mutex> lock(solar_wait_mutex_);
      solar_cv_.wait_for(lock,std::chrono::minutes(10),[this]{return !running_.load();});
    }
    curl_global_cleanup();
  }

  std::string status_json() {
    std::ostringstream out;
    std::lock_guard<std::mutex> lock(state_.mutex);
    out << "{\"mode\":\"" << json_escape(state_.mode) << "\","
        << "\"frequency_hz\":" << std::setprecision(12) << state_.frequency_hz << ','
        << "\"sample_rate\":" << state_.sample_rate << ','
        << "\"hopping\":" << (state_.hopping ? "true" : "false") << ','
        << "\"hop_index\":" << state_.hop_index << ",\"hop_count\":" << state_.hop_count << ','
        << "\"dwell_s\":" << state_.dwell_s << ",\"respot_s\":" << state_.respot_s << ",\"next_hop_s\":" << state_.next_hop_s << ','
        << "\"min_confidence\":" << state_.min_confidence << ','
        << "\"iq_samples\":" << state_.iq_samples.load() << ','
        << "\"iq_overflows\":" << state_.iq_overflows.load() << ','
        << "\"decoded_events\":" << state_.decoded_events.load() << ','
        << "\"retunes\":" << state_.retunes.load() << ','
        << "\"rbn_spots_queued\":" << skim_rbn_feed_spots(feed_) << ','
        << "\"telnet_clients\":" << skim_rbn_feed_clients(feed_) << ','
        << "\"telnet_lines_written\":" << skim_rbn_feed_lines(feed_) << ',';
    std::map<std::string,unsigned> bands;
    bool first=true; out << "\"stations\":[";
    const gint64 now_mono=g_get_monotonic_time();
    for (const auto &entry:state_.stations) {
      const SkimStation &st=entry.second; if(!first)out<<','; first=false;
      bands[band_for(st.freq_hz)]++;
      const double age_s=std::max(0.0,(now_mono-st.last_heard)/1000000.0);
      out << "{\"call\":\""<<json_escape(st.call)<<"\",\"mode\":\""<<json_escape(st.mode)<<"\",\"freq_hz\":"<<st.freq_hz
          <<",\"speed\":"<<st.speed<<",\"snr_db\":"<<st.snr_db<<",\"score\":"<<st.score
          <<",\"cq\":"<<(st.cq?"true":"false")<<",\"reports\":"<<st.reports<<",\"age_s\":"<<age_s<<'}';
    }
    out << "],\"band_activity\":{"; first=true;
    for(const auto &b:bands){if(!first)out<<',';first=false;out<<'\"'<<b.first<<"\":"<<b.second;}
    out << "},\"history_count\":";
    { std::lock_guard<std::mutex> hlock(state_.history_mutex);
      out<<state_.history.size();
      std::map<std::string,HistoryRecord> unique;
      const long long hour_now=static_cast<long long>(std::time(nullptr)/3600);
      for(const auto &r:state_.history){
        const std::string band=band_for(r.freq_hz);
        unique[r.call+"|"+band+"|"+r.mode]=r;
      }
      std::vector<HistoryRecord> display; display.reserve(unique.size());
      for(const auto &entry:unique) display.push_back(entry.second);
      std::sort(display.begin(),display.end(),[](const HistoryRecord&a,const HistoryRecord&b){return a.timestamp>b.timestamp;});
      if(display.size()>100) display.resize(100);
      out<<",\"history_unique_count\":"<<unique.size()<<",\"history\":["; first=true;
      for(const auto &r:display){if(!first)out<<',';first=false;out<<"{\"timestamp\":"<<r.timestamp<<",\"call\":\""<<json_escape(r.call)<<"\",\"freq_hz\":"<<r.freq_hz<<",\"band\":\""<<band_for(r.freq_hz)<<"\",\"mode\":\""<<json_escape(r.mode)<<"\",\"speed\":"<<r.speed<<",\"snr_db\":"<<r.snr_db<<'}';}
      out<<"],\"heatmap\":{"; first=true;
      for(const auto &b:state_.heatmap_counts){
        if(!first)out<<','; first=false;
        out<<'\"'<<b.first<<"\":[";
        for(int h=0;h<24;++h){
          if(h)out<<',';
          const long long stamp=state_.heatmap_hours[static_cast<size_t>(h)];
          const unsigned value=(stamp>=hour_now-23 && stamp<=hour_now)?b.second[static_cast<size_t>(h)]:0;
          out<<value;
        }
        out<<']';
      }
      out<<"}";
    }
    out << ",\"decode_trend_by_band\":{";
    { std::lock_guard<std::mutex> trend_lock(state_.trend_mutex); bool trend_first=true;
      const long long current_hour=static_cast<long long>(std::time(nullptr)/3600);
      for(const auto &entry:state_.decode_trend_counts){
        if(!trend_first) out<<','; trend_first=false; out<<'\"'<<entry.first<<"\":[";
        const auto hi=state_.decode_trend_hours.find(entry.first);
        for(int i=0;i<24;++i){if(i)out<<',';const long long wanted=current_hour-23+i;const size_t slot=static_cast<size_t>((wanted%24+24)%24);
          const uint64_t value=(hi!=state_.decode_trend_hours.end() && hi->second[slot]==wanted)?entry.second[slot]:0;out<<value;}
        out<<']';
      }
    }
    out << "},\"engine_dropped_blocks\":" << (pipeline_ ? skim_pipeline_dropped_blocks(pipeline_) : 0);
    { std::lock_guard<std::mutex> solar_lock(state_.solar_mutex); const auto &v=state_.solar;
      out << ",\"solar\":{\"available\":"<<(v.available?"true":"false")<<",\"solar_flux\":"<<v.solar_flux<<",\"a_index\":"<<v.a_index<<",\"k_index\":"<<v.k_index<<",\"sunspots\":"<<v.sunspots<<",\"xray\":\""<<json_escape(v.xray)<<"\",\"updated\":"<<v.updated<<'}'; }
    out << ",\"system\":" << system_metrics_json() << '}';
    return out.str();
  }
  std::string export_adif() {
    std::ostringstream out; out << "<ADIF_VER:5>3.1.4<EOH>\n";
    std::lock_guard<std::mutex> lock(state_.history_mutex);
    std::ifstream in(state_.history_path); std::string line;
    std::getline(in,line); // internal CSV header
    while(std::getline(in,line)) {
      std::istringstream row(line); HistoryRecord r; int cq=0; char comma;
      if(!(row>>r.timestamp>>comma)) continue;
      auto read_quoted=[&](std::string &v){char c;if(!row.get(c)||c!='\"')return false;while(row.get(c)){if(c=='\"'){if(row.peek()=='\"'){row.get(c);v+='\"';}else break;}else v+=c;}return true;};
      if(!read_quoted(r.call)||!(row>>comma)||!read_quoted(r.mode)) continue;
      if(!(row>>comma>>r.freq_hz>>comma>>r.speed>>comma>>r.snr_db>>comma>>r.score>>comma>>cq>>comma>>r.reports)) continue;
      std::tm tm{}; gmtime_r(&r.timestamp,&tm); char date[9],time[7];
      std::strftime(date,sizeof(date),"%Y%m%d",&tm); std::strftime(time,sizeof(time),"%H%M%S",&tm);
      std::ostringstream freq; freq<<std::fixed<<std::setprecision(3)<<r.freq_hz/1e6;
      const std::string freq_mhz=freq.str(), note="SKIMMER HEARD - NOT A CONFIRMED QSO";
      out<<"<CALL:"<<r.call.size()<<">"<<r.call<<"<QSO_DATE:8>"<<date<<"<TIME_ON:6>"<<time
         <<"<FREQ:"<<freq_mhz.size()<<">"<<freq_mhz
         <<"<MODE:"<<r.mode.size()<<">"<<r.mode<<"<BAND:"<<std::strlen(band_for(r.freq_hz))<<">"<<band_for(r.freq_hz)
         <<"<COMMENT:"<<note.size()<<">"<<note<<"<EOR>\n";
    }
    return out.str();
  }

  std::string read_csv() {
    std::lock_guard<std::mutex> lock(state_.history_mutex);
    std::ifstream in(state_.history_path);
    std::ostringstream out;
    out << "timestamp_utc,timestamp_unix,call,mode,freq_hz,speed,snr_db,score,cq,reports\r\n";
    if(!in) return out.str();
    std::string line; std::getline(in,line); // internal CSV header
    while(std::getline(in,line)) {
      const size_t comma=line.find(','); if(comma==std::string::npos) continue;
      const std::string epoch_text=line.substr(0,comma);
      char *end=nullptr; const long long epoch=std::strtoll(epoch_text.c_str(),&end,10);
      if(!end || *end!='\0') continue;
      const std::time_t ts=static_cast<std::time_t>(epoch); std::tm tm{}; gmtime_r(&ts,&tm);
      char stamp[32]{}; std::strftime(stamp,sizeof(stamp),"%Y-%m-%d %H:%M:%S UTC",&tm);
      out << csv_field(stamp) << ',' << epoch_text << line.substr(comma) << "\r\n";
    }
    return out.str();
  }

  bool clear_history() {
    std::lock_guard<std::mutex> lock(state_.history_mutex);
    std::ofstream out(state_.history_path,std::ios::trunc);
    if(!out) return false;
    out << "timestamp,call,mode,freq_hz,speed,snr_db,score,cq,reports\n";
    out.close();
    if(!out) return false;
    state_.history.clear();
    state_.heatmap_counts.clear();
    state_.heatmap_hours.fill(0);
    state_.daily_heatmap = HeatmapDay{};
    state_.daily_heatmap_date = utc_date(std::time(nullptr));
    // Keep queued end-of-day snapshots and JPG files: Clear history never
    // deletes the archive.
    return true;
  }

  void handle(int client) {
    char req[2048];
    const ssize_t n = ::recv(client, req, sizeof(req) - 1, 0);
    if (n <= 0) return;
    req[n] = '\0';
    std::string request(req, static_cast<size_t>(n));
    // Small dashboard POSTs may arrive split across TCP packets. Read the
    // remainder of the declared form body before parsing the control command.
    const size_t header_end = request.find("\r\n\r\n");
    if (header_end != std::string::npos && request.rfind("POST /api/control ", 0) == 0) {
      size_t content_length = 0;
      const size_t cl = request.find("Content-Length:");
      if (cl != std::string::npos && cl < header_end) {
        const size_t value_start = cl + std::strlen("Content-Length:");
        content_length = static_cast<size_t>(std::strtoul(request.c_str() + value_start, nullptr, 10));
      }
      size_t received = request.size() - (header_end + 4);
      while (received < content_length && request.size() < sizeof(req) - 1) {
        char extra[256];
        const size_t want = std::min(sizeof(extra), content_length - received);
        const ssize_t more = ::recv(client, extra, want, 0);
        if (more <= 0) break;
        request.append(extra, static_cast<size_t>(more));
        received += static_cast<size_t>(more);
      }
    }
    const bool api = request.rfind("GET /api/status ", 0) == 0;
    const bool control = request.rfind("POST /api/control ", 0) == 0;
    const bool page = request.rfind("GET / ", 0) == 0 || request.rfind("GET /index.html ", 0) == 0;
    const bool csv = request.rfind("GET /export.csv ", 0) == 0;
    const bool adif = request.rfind("GET /export.adi ", 0) == 0 || request.rfind("GET /export.adif ", 0) == 0;
    std::string control_body = "{\"ok\":false}";
    if (control) {
      const size_t split = request.find("\r\n\r\n");
      const std::string form = split == std::string::npos ? std::string() : request.substr(split + 4);
      if (form.rfind("action=clear_history", 0) == 0) {
        control_body = clear_history() ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"could not clear history file\"}";
      } else if (form.rfind("action=hop_on", 0) == 0 || form.rfind("action=hop_off", 0) == 0 ||
                 form.rfind("confidence=", 0) == 0) {
        { std::lock_guard<std::mutex> lock(state_.mutex); state_.control_commands.push_back(form); }
        control_body = "{\"ok\":true}";
      }
    }
    const std::string body = control ? control_body : api ? status_json() : page ? dashboard_html : csv ? read_csv() : adif ? export_adif() : "Not found\n";
    const std::string type = (api || control) ? "application/json; charset=utf-8" : page ? "text/html; charset=utf-8" : csv ? "text/csv; charset=utf-8" : adif ? "application/octet-stream" : "text/plain; charset=utf-8";
    const std::string status = (api || control || page || csv || adif) ? "200 OK" : "404 Not Found";
    std::ostringstream head;
    head << "HTTP/1.1 " << status << "\r\nContent-Type: " << type
         << (csv ? "\r\nContent-Disposition: attachment; filename=skimmer-history.csv" : adif ? "\r\nContent-Disposition: attachment; filename=skimmer-history.adi" : "")
         << "\r\nContent-Length: " << body.size()
         << "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    send_all(client, head.str() + body);
  }
  void serve() {
    while (running_.load()) {
      const int fd = fd_.load();
      if (fd < 0) break;
      sockaddr_in peer{};
      socklen_t len = sizeof(peer);
      const int client = ::accept(fd, reinterpret_cast<sockaddr *>(&peer), &len);
      if (client < 0) {
        if (!running_.load()) break;
        if (errno == EINTR) continue;
        continue;
      }
      handle(client);
      ::close(client);
    }
  }
  MonitorState &state_;
  SkimRbnFeed *feed_;
  SkimPipeline *pipeline_;
  std::atomic<bool> running_{false};
  std::atomic<int> fd_{-1};
  std::thread thread_;
  std::thread solar_thread_;
  std::thread heatmap_thread_;
  std::mutex heatmap_wait_mutex_;
  std::condition_variable heatmap_cv_;
  std::mutex solar_wait_mutex_;
  std::condition_variable solar_cv_;
  unsigned port_ = 0;
};

void monitor_set_tune(MonitorState &s, double f, size_t index,
                      bool hopping, unsigned dwell, size_t count) {
  std::lock_guard<std::mutex> lock(s.mutex);
  s.frequency_hz = f;
  s.hop_index = index;
  s.hopping = hopping;
  s.dwell_s = dwell;
  s.hop_count = count;
}
} // namespace

int main(int argc, char **argv) {
  Options opt;
  if (!parse_options(argc, argv, opt) || !load_hops(opt)) {
    usage(argv[0]);
    return 2;
  }
  if (opt.list_devices) { print_devices(); return 0; }
  verbose_output = opt.verbose;

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  SoapySDR::Device *dev = nullptr;
  SoapySDR::Stream *stream = nullptr;
  SkimRbnFeed *feed = nullptr;
  SkimPipeline *pipeline = nullptr;
  char *dict_path = nullptr;
  bool stream_active = false;
  std::unique_ptr<skim_ohfd::Bridge> ohfd;
  int exit_code = 1;
  MonitorState monitor_state;
  monitor_state.mode = opt.mode == "rtty" ? "RTTY" : "CW";
  monitor_state.frequency_hz = opt.frequency;
  monitor_state.sample_rate = opt.rate;
  monitor_state.hopping = !opt.hops.empty();
  monitor_state.hop_count = opt.hops.size();
  monitor_state.dwell_s = opt.hops.empty() ? opt.dwell_s : opt.hops.front().dwell_s;
  monitor_state.respot_s = opt.respot_s;
  monitor_state.min_confidence = opt.min_confidence;
  const char *data_dir = g_get_user_data_dir();
  monitor_state.history_path = std::string(data_dir) + "/skimmer-for-linux/history.csv";
  monitor_state.heatmap_archive_dir = std::string(data_dir) + "/skimmer-for-linux/heatmap-archive";
  std::error_code fs_error;
  std::filesystem::create_directories(std::filesystem::path(monitor_state.history_path).parent_path(), fs_error);
  if (fs_error) std::cerr << "History directory unavailable: " << fs_error.message() << "\n";
  std::filesystem::create_directories(monitor_state.heatmap_archive_dir, fs_error);
  if (fs_error) std::cerr << "Heatmap archive directory unavailable: " << fs_error.message() << "\n";
  if (!std::filesystem::exists(monitor_state.history_path)) {
    std::ofstream init(monitor_state.history_path);
    if (init) init << "timestamp,call,mode,freq_hz,speed,snr_db,score,cq,reports\n";
  }
  history_load(monitor_state);
  MonitorServer *monitor_server = nullptr;

  try {
    const SoapySDR::Kwargs args = SoapySDR::KwargsFromString(opt.device);
    dev = SoapySDR::Device::make(args);
    if (!dev) throw std::runtime_error("SoapySDR could not create the requested device");

    std::cout << "SoapySDR device: " << dev->getDriverKey() << " / "
              << dev->getHardwareKey() << "\n";
    dev->setSampleRate(SOAPY_SDR_RX, 0, opt.rate);
    const double actual_rate = dev->getSampleRate(SOAPY_SDR_RX, 0);
    if (std::fabs(actual_rate - opt.rate) > 1.0)
      throw std::runtime_error("Device did not accept the requested IQ sample rate");
    dev->setFrequency(SOAPY_SDR_RX, 0, opt.frequency);

    if (dev->hasDCOffsetMode(SOAPY_SDR_RX, 0)) dev->setDCOffsetMode(SOAPY_SDR_RX, 0, true);
    if (opt.gain >= 0.0) {
      if (dev->hasGainMode(SOAPY_SDR_RX, 0)) dev->setGainMode(SOAPY_SDR_RX, 0, false);
      dev->setGain(SOAPY_SDR_RX, 0, opt.gain);
    } else if (dev->hasGainMode(SOAPY_SDR_RX, 0)) {
      dev->setGainMode(SOAPY_SDR_RX, 0, true);
    }

    const std::vector<size_t> channels{0};
    stream = dev->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32, channels);
    if (!stream) throw std::runtime_error("SoapySDR setupStream returned null");
    const int activate = dev->activateStream(stream);
    if (activate != 0)
      throw std::runtime_error(std::string("SoapySDR activateStream failed: ") + SoapySDR::errToStr(activate));
    stream_active = true;
    if (!opt.ohfd_binary.empty()) {
      ohfd.reset(new skim_ohfd::Bridge(opt.ohfd_binary, opt.call,
                                       opt.ohfd_grid, opt.ohfd_log,
                                       opt.ohfd_directory, opt.ohfd_pskreporter));
      ohfd->start();
      std::cout << "OHFD side-channel: enabled (shared SDR IQ, 800 Hz CF32)\n";
      if (opt.ohfd_pskreporter)
        std::cout << "OHFD PSKReporter: enabled (IPFIX/UDP, report.pskreporter.info:4739)\n";
    }

    GError *gerr = nullptr;
    feed = skim_rbn_feed_new(opt.call.c_str(), static_cast<guint16>(opt.port), &gerr);
    if (!feed) {
      const std::string why = gerr ? gerr->message : "could not start Telnet feed";
      if (gerr) g_error_free(gerr);
      throw std::runtime_error(why);
    }

    SkimPipelineConfig cfg{};
    cfg.mode = opt.mode == "rtty" ? SKIM_PIPELINE_MODE_RTTY : SKIM_PIPELINE_MODE_CW;
    cfg.cw_engine = SKIM_CW_ENGINE_V2;
    cfg.chan_bw_hz = opt.mode == "rtty" ? 250.0 : 125.0;
    cfg.rbn_respot_s = opt.respot_s;
    cfg.min_decode_confidence = opt.min_confidence;
    dict_path = g_build_filename(g_get_user_config_dir(), "skimmer-for-linux",
                                 "master.scp", nullptr);
    cfg.dict_path = g_file_test(dict_path, G_FILE_TEST_EXISTS) ? dict_path : nullptr;
    cfg.decode_log_path = opt.log.empty() ? nullptr : opt.log.c_str();
    cfg.diagnostic_log_path = opt.diag_log.empty() ? nullptr : opt.diag_log.c_str();
    cfg.rbn = feed;
    cfg.rbn_min_score = 0.85;
    pipeline = skim_pipeline_new(&cfg);
    skim_pipeline_set_text_cb(pipeline, text_cb, &monitor_state);
    skim_pipeline_set_station_cb(pipeline, station_cb, &monitor_state);
    skim_pipeline_set_station_gone_cb(pipeline, station_gone_cb, &monitor_state);
    if (!skim_pipeline_start_headless(pipeline, &gerr)) {
      const std::string why = gerr ? gerr->message : "could not start decode pipeline";
      if (gerr) g_error_free(gerr);
      throw std::runtime_error(why);
    }

    if (opt.http_enabled) {
      monitor_server = new MonitorServer(monitor_state, feed, pipeline);
      if (!monitor_server->start(opt.http_port)) {
        delete monitor_server;
        monitor_server = nullptr;
        throw std::runtime_error("could not start LAN HTTP monitor");
      }
    }

    std::cout << "Skimmer running: " << (opt.mode == "rtty" ? "RTTY" : "CW")
              << " · " << actual_rate / 1000.0 << " kS/s · "
              << opt.frequency / 1e6 << " MHz\n";
    if (monitor_server) {
      struct ifaddrs *ifaddr = nullptr;
      std::vector<std::string> urls;
      if (getifaddrs(&ifaddr) == 0) {
        for (auto *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
          if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET ||
              (ifa->ifa_flags & IFF_LOOPBACK)) continue;
          char ip[INET_ADDRSTRLEN]{};
          auto *sin = reinterpret_cast<sockaddr_in *>(ifa->ifa_addr);
          if (inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip)))
            urls.push_back(std::string("http://") + ip + ":" + std::to_string(monitor_server->port()) + "/");
        }
        freeifaddrs(ifaddr);
      }
      for (const auto &url : urls) std::cout << "Dashboard: " << url << "\n";
      if (urls.empty()) std::cout << "Dashboard listening on LAN port " << monitor_server->port() << "\n";
    }
    std::cout << "RBN Telnet feed: 127.0.0.1:" << skim_rbn_feed_port(feed)
              << " · Spotter: " << opt.call << "\n";
    if (opt.verbose) {
      std::cout << "Decoder: " << skim_pipeline_cw_engine_name(pipeline)
                << " · confidence: " << opt.min_confidence
                << " · respot: " << opt.respot_s << " s\n"
                << "Commands: freq <Hz>, next, hop on|off, quit\n";
    }
    if (!opt.log.empty()) std::cout << "Decode log: " << opt.log << "\n";
    if (!opt.diag_log.empty()) std::cout << "Diagnostics: " << opt.diag_log << "\n";

    size_t hop_index = 0;
    bool hopping = !opt.hops.empty();
    unsigned active_dwell = opt.hops.empty() ? opt.dwell_s : opt.hops.front().dwell_s;
    auto next_hop_at = std::chrono::steady_clock::now() + std::chrono::seconds(active_dwell);
    auto discard_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    auto tune = [&](double f, size_t idx, bool from_hop) {
      dev->setFrequency(SOAPY_SDR_RX, 0, f);
      opt.frequency = f;
      discard_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
      const uint64_t retune_no =
          monitor_state.retunes.fetch_add(1, std::memory_order_relaxed) + 1;
      skim_pipeline_note_source_event(pipeline, "retune_requested", f,
                                      static_cast<gint64>(retune_no),
                                      from_hop ? "automatic_hop" : "manual");
      const unsigned dwell = (!opt.hops.empty() && from_hop) ? opt.hops[idx].dwell_s : opt.dwell_s;
      monitor_set_tune(monitor_state, f, idx, hopping, dwell, opt.hops.size());
      if (opt.verbose) std::cout << "RF centre changed to " << f << " Hz\n";
    };
    auto advance_hop = [&]() {
      if (opt.hops.empty()) return;
      hop_index = (hop_index + 1) % opt.hops.size();
      active_dwell = opt.hops[hop_index].dwell_s;
      tune(opt.hops[hop_index].frequency_hz, hop_index, true);
      next_hop_at = std::chrono::steady_clock::now() + std::chrono::seconds(active_dwell);
    };
    monitor_set_tune(monitor_state, opt.frequency, 0, hopping, active_dwell, opt.hops.size());

    constexpr size_t chunk = 8192;
    std::vector<float> iq(chunk * 2);
    void *buffers[] = {iq.data()};
    while (running) {
      auto now = std::chrono::steady_clock::now();
      std::deque<std::string> pending_controls;
      { std::lock_guard<std::mutex> lock(monitor_state.mutex);
        pending_controls.swap(monitor_state.control_commands); }
      for (const auto &command_text : pending_controls) {
        if (command_text.rfind("action=hop_on", 0) == 0 && !opt.hops.empty()) {
          hopping = true;
          next_hop_at = std::chrono::steady_clock::now() + std::chrono::seconds(active_dwell);
          monitor_set_tune(monitor_state, opt.frequency, hop_index, true, active_dwell, opt.hops.size());
        } else if (command_text.rfind("action=hop_off", 0) == 0) {
          hopping = false;
          monitor_set_tune(monitor_state, opt.frequency, hop_index, false, active_dwell, opt.hops.size());
        } else if (command_text.rfind("confidence=", 0) == 0) {
          const std::string value = command_text.substr(11);
          char *end = nullptr;
          const double confidence = std::strtod(value.c_str(), &end);
          if (end && *end == '\0' && std::isfinite(confidence) && confidence >= 0.0 && confidence <= 1.0) {
            skim_pipeline_set_min_decode_confidence(pipeline, confidence);
            std::lock_guard<std::mutex> lock(monitor_state.mutex);
            monitor_state.min_confidence = confidence;
          }
        }
      }
      if (hopping && now >= next_hop_at) advance_hop();

      struct pollfd input_fd { STDIN_FILENO, POLLIN, 0 };
      if (poll(&input_fd, 1, 0) > 0 && (input_fd.revents & POLLIN)) {
        std::string line;
        if (std::getline(std::cin, line)) {
          std::istringstream command(line);
          std::string verb;
          command >> verb;
          if (verb == "quit" || verb == "q") { running = 0; break; }
          else if (verb == "freq" || verb == "f") {
            double next_frequency = 0.0;
            if (command >> next_frequency && std::isfinite(next_frequency) && next_frequency > 0.0) {
              hopping = false;
              tune(next_frequency, hop_index, false);
              monitor_set_tune(monitor_state, next_frequency, hop_index, false, opt.dwell_s, opt.hops.size());
            } else std::cerr << "Usage: freq <frequency in Hz>\n";
          } else if (verb == "next") {
            if (!opt.hops.empty()) { hopping = true; advance_hop(); }
            else std::cerr << "No --hop-file configured\n";
          } else if (verb == "hop") {
            std::string action; command >> action;
            if (action == "off") { hopping = false; monitor_set_tune(monitor_state, opt.frequency, hop_index, false, active_dwell, opt.hops.size()); }
            else if (action == "on" && !opt.hops.empty()) { hopping = true; next_hop_at = std::chrono::steady_clock::now() + std::chrono::seconds(active_dwell); monitor_set_tune(monitor_state, opt.frequency, hop_index, true, active_dwell, opt.hops.size()); }
            else std::cerr << "Usage: hop on|off (requires --hop-file)\n";
          } else if (!verb.empty()) std::cerr << "Commands: freq <Hz>, next, hop on|off, quit\n";
        }
      }

      int flags = 0;
      long long time_ns = 0;
      const int n = dev->readStream(stream, buffers, chunk, flags, time_ns, 200000);
      if (n == SOAPY_SDR_TIMEOUT) continue;
      if (n == SOAPY_SDR_OVERFLOW) {
        const uint64_t overflow_no =
            monitor_state.iq_overflows.fetch_add(1, std::memory_order_relaxed) + 1;
        skim_pipeline_note_source_event(pipeline, "iq_overflow", opt.frequency,
                                        static_cast<gint64>(overflow_no),
                                        "SOAPY_SDR_OVERFLOW; samples lost");
        if (opt.verbose) std::cerr << "SoapySDR: RX overflow (samples lost)\n";
        continue;
      }
      if (n < 0) {
        const std::string detail = SoapySDR::errToStr(n);
        skim_pipeline_note_source_event(pipeline, "source_error", opt.frequency,
                                        n, detail.c_str());
        throw std::runtime_error(std::string("SoapySDR readStream failed: ") + detail);
      }
      if (n == 0) continue;
      if (std::chrono::steady_clock::now() < discard_until) continue;
      if (opt.invert_iq) {
        for (int i = 0; i < n; ++i) iq[2 * i + 1] = -iq[2 * i + 1];
      }
      skim_pipeline_feed_live(pipeline, iq.data(), static_cast<guint>(n), actual_rate, opt.frequency);
      if (ohfd) ohfd->feed(iq.data(), static_cast<size_t>(n),
                           opt.ohfd_dial_hz > 0.0 ? opt.ohfd_dial_hz : opt.frequency,
                           opt.frequency, actual_rate);
      monitor_state.iq_samples.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
      if (hopping) {
        const double remain = std::chrono::duration<double>(next_hop_at - std::chrono::steady_clock::now()).count();
        std::lock_guard<std::mutex> lock(monitor_state.mutex);
        monitor_state.next_hop_s = std::max(0.0, remain);
      } else {
        std::lock_guard<std::mutex> lock(monitor_state.mutex);
        monitor_state.next_hop_s = -1.0;
      }
    }
    exit_code = 0;
  } catch (const std::exception &e) {
    std::cerr << "skimmer-soapy: " << e.what() << "\n";
  }

  if (monitor_server) { monitor_server->stop(); delete monitor_server; }
  if (ohfd) ohfd->stop();
  if (pipeline) { skim_pipeline_stop(pipeline); skim_pipeline_free(pipeline); }
  g_free(dict_path);
  if (feed) skim_rbn_feed_free(feed);
  if (dev && stream) {
    if (stream_active) dev->deactivateStream(stream);
    dev->closeStream(stream);
  }
  if (dev) SoapySDR::Device::unmake(dev);
  return exit_code;
}
