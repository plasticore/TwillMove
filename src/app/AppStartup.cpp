// Bitwig-style Startup Hub / Projects Manager in Material 3 Expressive (Studio Indigo Dark).
#include "app/App.h"
#include "app/FactoryCollections.h"
#include "app/Paper.h"
#include "model/ProjectFile.h"
#include "model/Scale.h"

#include <algorithm>
#include <cstdio>

namespace twill {
namespace {
constexpr const char* kStartupTabs[4] = {"HOME", "PROJECTS", "NEW", "SYSTEM"};
constexpr const char* kStartupTabDesc[4] = {"Resume & recent", "Manage saved .twill", "Blank & templates", "Tools & settings"};
constexpr const char* kProjectsDir = "projects";
constexpr size_t kMaxScannedProjects = 64;

int startup_item_count(int tab, size_t n_projects) {
  switch (tab) {
    case 0: return 1 + int(std::min<size_t>(n_projects, 5));  // Continue + up to 5 recent
    case 1: return int(n_projects);
    case 2: return 1 + kFactoryCollectionCount;               // Blank + 5 collections
    case 3: return 6;                                         // Portable, Drafts, Quick Start, Theme, Controls, About
    default: return 0;
  }
}

std::string format_kb(size_t bytes) {
  char buf[32];
  if (bytes < 1024) std::snprintf(buf, sizeof buf, "%zu B", bytes);
  else std::snprintf(buf, sizeof buf, "%.1f KB", double(bytes) / 1024.0);
  return buf;
}

std::string unique_copy_name(const std::string& base, const std::vector<Platform::DirEntry>& existing) {
  auto taken = [&](const std::string& n) {
    const std::string target = n + ".twill";
    for (const auto& e : existing) if (!e.is_dir && e.name == target) return true;
    return false;
  };
  std::string cand = base + "_copy";
  for (int i = 2; taken(cand) && i < 100; ++i) cand = base + "_copy" + std::to_string(i);
  return cand;
}
}  // namespace

void App::refresh_startup_projects() {
  startup_.projects.clear();
  std::vector<Platform::DirEntry> entries;
  p_.list_dir(kProjectsDir, entries);
  std::vector<std::string> names;
  for (const auto& e : entries) {
    if (e.is_dir || e.name.size() < 7 || e.name.compare(e.name.size() - 6, 6, ".twill") != 0) continue;
    names.push_back(e.name.substr(0, e.name.size() - 6));
  }
  std::sort(names.begin(), names.end());
  for (size_t i = 0; i < names.size() && i < kMaxScannedProjects; ++i) {
    StartupProjectEntry item;
    item.name = names[i];
    std::vector<uint8_t> bytes;
    const std::string path = std::string(kProjectsDir) + "/" + names[i] + ".twill";
    if (p_.read_file(path.c_str(), bytes) && !bytes.empty()) {
      item.bytes = bytes.size();
      Project probe;
      std::string err;
      if (load_project(bytes.data(), bytes.size(), probe, err)) {
        item.valid = true;
        item.tempo = probe.tempo;
        item.tracks = int(probe.tracks.size());
        item.clips = int(probe.clips.size());
        item.key = probe.key;
        item.scale = probe.scale;
      }
    }
    startup_.projects.push_back(std::move(item));
  }
  const int count = startup_item_count(startup_.tab, startup_.projects.size());
  if (count <= 0) startup_.sel = 0;
  else startup_.sel = std::clamp(startup_.sel, 0, count - 1);
}

void App::open_startup() {
  if (performance_open()) release_performance(true);
  close_performance_macro();
  close_inspector();
  startup_.open = true;
  refresh_startup_projects();
  invalidate_all();
}

void App::close_startup() {
  if (!startup_.open) return;
  startup_.open = false;
  input_.consume_held();
  invalidate_all();
}

bool App::duplicate_project_file(const std::string& name) {
  std::vector<uint8_t> bytes;
  const std::string src = std::string(kProjectsDir) + "/" + name + ".twill";
  if (!p_.read_file(src.c_str(), bytes) || bytes.empty()) {
    message("Could not read project", 3);
    return false;
  }
  std::vector<Platform::DirEntry> entries;
  p_.list_dir(kProjectsDir, entries);
  const std::string dst_name = unique_copy_name(name, entries);
  const std::string dst = std::string(kProjectsDir) + "/" + dst_name + ".twill";
  if (!p_.write_file(dst.c_str(), bytes)) {
    message("Duplicate failed", 3);
    return false;
  }
  refresh_startup_projects();
  message("Duplicated as \"" + dst_name + "\"", 3);
  invalidate_all();
  return true;
}

bool App::delete_project_file(const std::string& name) {
  const std::string path = std::string(kProjectsDir) + "/" + name + ".twill";
  if (!p_.remove_file(path.c_str())) {
    message("Delete failed", 3);
    return false;
  }
  if (named_save_.leaf == name) named_save_ = {};
  refresh_startup_projects();
  message("Deleted \"" + name + "\"", 3);
  invalidate_all();
  return true;
}

void App::open_startup_item_menu() {
  const int tab = startup_.tab;
  std::string proj_name;
  if (tab == 0 && startup_.sel > 0 && startup_.sel - 1 < int(startup_.projects.size()))
    proj_name = startup_.projects[size_t(startup_.sel - 1)].name;
  else if (tab == 1 && startup_.sel < int(startup_.projects.size()))
    proj_name = startup_.projects[size_t(startup_.sel)].name;

  if (proj_name.empty()) {
    if (tab == 2) {
      startup_.new_demo = !startup_.new_demo;
      message(startup_.new_demo ? "Templates: Demo mode" : "Templates: Starter mode", 2);
      invalidate_all();
    }
    return;
  }

  std::vector<InspectorField> items;
  items.push_back({"Open project", [] { return std::string("press A"); }, nullptr, [this, proj_name] {
    close_inspector();
    if (confirm_discard("load") && load_project_file(proj_name)) {
      close_startup();
      message("Loaded \"" + proj_name + "\"", 3);
    }
  }});
  items.push_back({"Duplicate", [] { return std::string("copy .twill"); }, nullptr, [this, proj_name] {
    close_inspector();
    duplicate_project_file(proj_name);
  }});
  items.push_back({"Save current as new", [] { return std::string("press A"); }, nullptr, [this] {
    close_inspector();
    if (save_project_file()) {
      refresh_startup_projects();
      message("Saved \"" + named_save_.leaf + "\"", 3);
    }
  }});
  items.push_back({"Delete project", [] { return std::string("confirm twice"); }, nullptr, [this, proj_name] {
    const std::string what = "delete " + proj_name;
    if (!confirm_twice(what.c_str(), "Delete \"" + proj_name + ".twill\"? Press A again.")) return;
    close_inspector();
    delete_project_file(proj_name);
  }});
  open_inspector(proj_name, std::move(items), "Project actions");
}

void App::activate_startup_item() {
  const int tab = startup_.tab;
  const int sel = startup_.sel;
  if (tab == 0) {
    if (sel == 0) {
      close_startup();
      return;
    }
    const int idx = sel - 1;
    if (idx >= 0 && idx < int(startup_.projects.size())) {
      const std::string name = startup_.projects[size_t(idx)].name;
      if (confirm_discard("load") && load_project_file(name)) {
        close_startup();
        message("Loaded \"" + name + "\"", 3);
      }
    }
    return;
  }
  if (tab == 1) {
    if (sel >= 0 && sel < int(startup_.projects.size())) {
      const std::string name = startup_.projects[size_t(sel)].name;
      if (confirm_discard("load") && load_project_file(name)) {
        close_startup();
        message("Loaded \"" + name + "\"", 3);
      }
    } else if (startup_.projects.empty()) {
      if (save_project_file()) {
        refresh_startup_projects();
        message("Saved \"" + named_save_.leaf + "\"", 3);
      }
    }
    return;
  }
  if (tab == 2) {
    if (sel == 0) {
      if (!confirm_discard("start a new project")) return;
      new_project();
      close_startup();
      message("New project", 3);
      return;
    }
    const int cidx = sel - 1;
    if (cidx >= 0 && cidx < kFactoryCollectionCount) {
      collection_index_ = cidx;
      const uint64_t prev_rev = history_.revision();
      open_collection_project(startup_.new_demo);
      if (history_.revision() != prev_rev) {
        close_startup();
      }
    }
    return;
  }
  if (tab == 3) {
    switch (sel) {
      case 0: open_portable_list(); break;
      case 1: open_drafts(); break;
      case 2: open_quick_start(); break;
      case 3: set_dark_mode(!dark_mode()); invalidate_all(); break;
      case 4: open_controls(); break;
      case 5: open_about(); break;
    }
  }
}

void App::handle_startup() {
  const InputTracker& in = input_;
  if (in.pressed(kB)) {
    close_startup();
    return;
  }
  if (in.pressed(kL) || in.pressed(kL2)) {
    startup_.tab = (startup_.tab + 3) % 4;
    startup_.sel = 0;
    startup_.scroll = 0;
    invalidate_all();
    return;
  }
  if (in.pressed(kR) || in.pressed(kR2)) {
    startup_.tab = (startup_.tab + 1) % 4;
    startup_.sel = 0;
    startup_.scroll = 0;
    invalidate_all();
    return;
  }
  const int n = startup_item_count(startup_.tab, startup_.projects.size());
  if (n > 0) {
    if (in.pressed_or_repeat(kDown)) {
      startup_.sel = (startup_.sel + 1) % n;
      invalidate_all();
    } else if (in.pressed_or_repeat(kUp)) {
      startup_.sel = (startup_.sel + n - 1) % n;
      invalidate_all();
    }
  }
  if (startup_.tab == 2 && (in.pressed(kLeft) || in.pressed(kRight))) {
    startup_.new_demo = !startup_.new_demo;
    invalidate_all();
    return;
  }
  if (in.pressed(kY)) {
    if (startup_.tab == 2) {
      startup_.new_demo = !startup_.new_demo;
      invalidate_all();
    } else if (startup_.tab == 0 && startup_.sel > 0 && startup_.sel - 1 < int(startup_.projects.size())) {
      duplicate_project_file(startup_.projects[size_t(startup_.sel - 1)].name);
    } else if (startup_.tab == 1 && startup_.sel < int(startup_.projects.size())) {
      duplicate_project_file(startup_.projects[size_t(startup_.sel)].name);
    }
    return;
  }
  if (in.pressed(kX)) {
    open_startup_item_menu();
    return;
  }
  if (in.pressed(kA) || in.pressed(kStart)) {
    activate_startup_item();
  }
}

void App::draw_startup(Canvas& c) {
  const Theme& th = theme_;
  const Rect& r = content_;
  c.fill(r, th.background);

  const Font& title_f = Font::get(FontFace::CondensedBold, u(18));
  const Font& h_f = Font::get(FontFace::CondensedBold, u(14));
  const Font& body_f = Font::get(FontFace::CondensedSemiBold, u(12));
  const Font& small_f = Font::get(FontFace::CondensedSemiBold, u(10));
  const float sp = u(0.4f);
  const int m = int(u(8));
  const int gap = int(u(8));

  // 3-column Bitwig-inspired dashboard layout.
  const int rail_w = std::min(int(u(104)), r.w / 4);
  const int detail_w = std::min(int(u(156)), r.w / 3);
  const Rect rail{r.x + m, r.y + m, rail_w, r.h - 2 * m};
  const Rect detail{r.right() - m - detail_w, r.y + m, detail_w, r.h - 2 * m};
  const Rect main_pane{rail.right() + gap, r.y + m, detail.x - gap - (rail.right() + gap), r.h - 2 * m};

  // --- 1. Left Navigation Rail ---
  c.fill_rounded(rail, u(18), th.surface_low);
  c.stroke_rounded(rail, u(18), std::max(1, int(u(1))), th.outline_var);
  const int rp = int(u(10));
  c.fill_circle(float(rail.x + rp + u(6)), float(rail.y + rp + u(8)), u(6), th.primary);
  c.text(h_f, rail.x + rp + u(17), rail.y + rp + u(13), "TWILL", th.text);
  c.text(small_f, rail.x + rp, rail.y + rp + u(28), "STARTUP HUB", th.text_secondary, sp);

  int ry = rail.y + int(u(48));
  const int tab_h = int(u(34));
  for (int i = 0; i < 4; ++i) {
    const Rect tb{rail.x + int(u(6)), ry, rail.w - int(u(12)), tab_h};
    const bool active = startup_.tab == i;
    c.fill_rounded(tb, tb.h * 0.5f, active ? th.primary : th.surface_low);
    c.text(h_f, tb.x + int(u(12)), h_f.baseline_in(tb.y, tb.h - int(u(8))),
           kStartupTabs[i], active ? th.on_primary : th.text);
    c.text(small_f, tb.x + int(u(12)), tb.bottom() - int(u(6)),
           fit_text(small_f, kStartupTabDesc[i], float(tb.w - int(u(18)))).c_str(),
           active ? th.on_primary.with_alpha(200) : th.text_secondary);
    ry += tab_h + int(u(6));
  }

  // Project count pill anchored at bottom of rail.
  const std::string cnt = std::to_string(startup_.projects.size()) + " SAVED";
  const Rect cnt_pill{rail.x + int(u(8)), rail.bottom() - int(u(28)), rail.w - int(u(16)), int(u(20))};
  draw_m3_chip(c, small_f, cnt_pill, cnt.c_str(), th.surface_high, th.text_secondary, sp);

  // --- 2. Center Main Pane ---
  c.fill_rounded(main_pane, u(18), th.surface_low);
  c.stroke_rounded(main_pane, u(18), std::max(1, int(u(1))), th.outline_var);
  const int mp = int(u(12));
  c.text(title_f, main_pane.x + mp, main_pane.y + int(u(24)), kStartupTabs[startup_.tab], th.text);
  if (startup_.tab == 2) {
    const char* mode_lbl = startup_.new_demo ? "DEMO (WITH CLIPS)" : "STARTER (EMPTY)";
    const int mw = int(small_f.measure(mode_lbl) + u(16));
    const Rect mpill{main_pane.right() - mp - mw, main_pane.y + int(u(8)), mw, int(u(19))};
    draw_m3_chip(c, small_f, mpill, mode_lbl,
                 startup_.new_demo ? th.primary_container : th.secondary_container,
                 startup_.new_demo ? th.on_primary_container : th.on_secondary_container);
  }
  const int list_top = main_pane.y + int(u(34));
  const int list_h = main_pane.bottom() - list_top - int(u(8));
  const int card_h = startup_.tab == 2 ? int(u(37)) : int(u(42));
  const int card_gap = int(u(5));
  const int visible = std::max(1, list_h / (card_h + card_gap));
  const int total = startup_item_count(startup_.tab, startup_.projects.size());
  if (startup_.sel < startup_.scroll) startup_.scroll = startup_.sel;
  if (startup_.sel >= startup_.scroll + visible) startup_.scroll = startup_.sel - visible + 1;
  startup_.scroll = std::max(0, std::min(startup_.scroll, std::max(0, total - visible)));

  const Rect saved_clip = c.clip();
  c.set_clip(saved_clip.intersect(Rect{main_pane.x + 2, list_top, main_pane.w - 4, list_h}));
  const auto draw_item_card = [&](int idx, const std::string& label, const std::string& sub,
                                  const char* badge, Color badge_bg, Color badge_fg) {
    const int row = idx - startup_.scroll;
    const Rect box{main_pane.x + int(u(8)), list_top + row * (card_h + card_gap),
                   main_pane.w - int(u(16)), card_h};
    const bool sel = idx == startup_.sel;
    const float rad = sel ? u(16) : u(12);
    c.fill_rounded(box, rad, sel ? th.primary_container : th.surface_high);
    if (sel) c.stroke_rounded(box, rad, std::max(2, int(u(2))), th.primary);
    const Color fg = sel ? th.on_primary_container : th.text;
    const Color sfg = sel ? th.on_primary_container.with_alpha(200) : th.text_secondary;
    int max_text = box.w - int(u(20));
    if (badge && *badge) {
      const int bw = int(small_f.measure(badge) + u(14));
      const Rect bp{box.right() - int(u(10)) - bw, box.y + (box.h - int(u(18))) / 2, bw, int(u(18))};
      draw_m3_chip(c, small_f, bp, badge, badge_bg, badge_fg);
      max_text -= bw + int(u(8));
    }
    c.text(h_f, box.x + int(u(12)), box.y + int(u(card_h < int(u(40)) ? 16 : 18)),
           fit_text(h_f, label, float(max_text)).c_str(), fg);
    c.text(small_f, box.x + int(u(12)), box.y + int(u(card_h < int(u(40)) ? 30 : 33)),
           fit_text(small_f, sub, float(max_text)).c_str(), sfg);
  };

  if (total == 0) {
    const char* empty = "No saved projects yet — press A to save current";
    c.text(body_f, main_pane.x + mp, list_top + int(u(30)),
           fit_text(body_f, empty, float(main_pane.w - 2 * mp)).c_str(), th.text_secondary);
  }
  for (int i = startup_.scroll; i < total && i < startup_.scroll + visible; ++i) {
    if (startup_.tab == 0) {
      if (i == 0) {
        char sub[64];
        std::snprintf(sub, sizeof sub, "%.0f BPM  /  %d tracks  /  %d clips",
                      project_.tempo, int(project_.tracks.size()), int(project_.clips.size()));
        draw_item_card(i, project_.name.empty() ? "Current Session" : project_.name, sub,
                       "CONTINUE", th.primary, th.on_primary);
      } else {
        const auto& p = startup_.projects[size_t(i - 1)];
        char sub[80];
        if (p.valid)
          std::snprintf(sub, sizeof sub, "%.0f BPM  /  %s %s  /  %d trk",
                        p.tempo, key_name(p.key), scale_name(p.scale), p.tracks);
        else
          std::snprintf(sub, sizeof sub, "%s", format_kb(p.bytes).c_str());
        draw_item_card(i, p.name, sub, "OPEN", th.surface_highest, th.text);
      }
    } else if (startup_.tab == 1) {
      const auto& p = startup_.projects[size_t(i)];
      char sub[80];
      if (p.valid)
        std::snprintf(sub, sizeof sub, "%.0f BPM  /  %s %s  /  %d trk  /  %d clips",
                      p.tempo, key_name(p.key), scale_name(p.scale), p.tracks, p.clips);
      else
        std::snprintf(sub, sizeof sub, "Unreadable project  /  %s", format_kb(p.bytes).c_str());
      draw_item_card(i, p.name, sub, format_kb(p.bytes).c_str(), th.surface_highest, th.text_secondary);
    } else if (startup_.tab == 2) {
      if (i == 0) {
        draw_item_card(i, "Blank Project", "Clean 100 BPM / C Minor workspace",
                       "EMPTY", th.secondary_container, th.on_secondary_container);
      } else {
        const int ci = i - 1;
        static const char* const kColDesc[kFactoryCollectionCount] = {
            "96 BPM / D Dorian / Dusty boom-bap",
            "124 BPM / A Minor / Deep house groove",
            "78 BPM / F Major / Ambient keys",
            "112 BPM / A Minor / Synthwave night",
            "84 BPM / D Dorian / Lo-Fi tape warmth",
        };
        draw_item_card(i, factory_collection_name(ci), kColDesc[ci],
                       startup_.new_demo ? "DEMO" : "STARTER",
                       th.tertiary_container, th.on_tertiary_container);
      }
    } else {
      static const char* const kSysTitle[6] = {"Open portable", "Drafts", "Quick start", "Theme", "Controls", "About"};
      const std::string sys_sub[6] = {
          "Browse portable/ folders",
          std::to_string(drafts_.size()) + " recent recovery drafts",
          "Pick a factory starter fast",
          dark_mode() ? "Current: Dark (Studio Indigo)" : "Current: Light (Studio Indigo)",
          "Full handheld button guide",
          build_id(),
      };
      draw_item_card(i, kSysTitle[i], sys_sub[i], "OPEN", th.surface_highest, th.text);
    }
  }
  c.set_clip(saved_clip);

  // --- 3. Right Detail Preview Sidebar ---
  c.fill_rounded(detail, u(18), th.surface_low);
  c.stroke_rounded(detail, u(18), std::max(1, int(u(1))), th.outline_var);
  const int dp = int(u(12));
  const Rect hero{detail.x + dp, detail.y + dp, detail.w - 2 * dp, int(u(82))};
  c.fill_rounded(hero, u(16), th.primary_container);

  std::string d_tag = "CURRENT SESSION", d_name = project_.name.empty() ? "Untitled" : project_.name;
  std::string d_bpm = std::to_string(int(project_.tempo)) + " BPM";
  std::string d_key = std::string(key_name(project_.key)) + " " + scale_name(project_.scale);
  std::string d_trk = std::to_string(project_.tracks.size());
  std::string d_clp = std::to_string(project_.clips.size());
  std::string d_cta = "OPEN / RESUME";

  if ((startup_.tab == 0 && startup_.sel > 0) || startup_.tab == 1) {
    const int pi = startup_.tab == 0 ? startup_.sel - 1 : startup_.sel;
    if (pi >= 0 && pi < int(startup_.projects.size())) {
      const auto& p = startup_.projects[size_t(pi)];
      d_tag = "SAVED PROJECT";
      d_name = p.name;
      d_bpm = p.valid ? std::to_string(int(p.tempo)) + " BPM" : "--";
      d_key = p.valid ? std::string(key_name(p.key)) + " " + scale_name(p.scale) : "--";
      d_trk = p.valid ? std::to_string(p.tracks) : "--";
      d_clp = p.valid ? std::to_string(p.clips) : format_kb(p.bytes);
      d_cta = "OPEN PROJECT";
    }
  } else if (startup_.tab == 2) {
    d_tag = startup_.sel == 0 ? "BLANK WORKSPACE" : "FACTORY TEMPLATE";
    d_name = startup_.sel == 0 ? "Blank Project" : factory_collection_name(startup_.sel - 1);
    d_bpm = startup_.sel == 0 ? "100 BPM" : "PRESET";
    d_key = startup_.sel == 0 ? "C Minor" : (startup_.new_demo ? "DEMO" : "STARTER");
    d_trk = "8";
    d_clp = (startup_.sel > 0 && startup_.new_demo) ? "READY" : "0";
    d_cta = startup_.sel == 0 ? "CREATE BLANK" : (startup_.new_demo ? "LOAD DEMO" : "NEW STARTER");
  } else if (startup_.tab == 3) {
    d_tag = "SYSTEM";
    d_name = "Tools & Help";
    d_bpm = "48 kHz";
    d_key = dark_mode() ? "DARK" : "LIGHT";
    d_trk = "--";
    d_clp = "--";
    d_cta = "OPEN";
  }

  c.text(small_f, hero.x + int(u(10)), hero.y + int(u(18)), d_tag.c_str(),
         th.on_primary_container.with_alpha(200), sp);
  c.text(title_f, hero.x + int(u(10)), hero.y + int(u(46)),
         fit_text(title_f, caps(d_name), float(hero.w - int(u(20)))).c_str(), th.on_primary_container);
  draw_m3_chip(c, small_f, Rect{hero.x + int(u(10)), hero.bottom() - int(u(24)), int(u(68)), int(u(16))},
               d_bpm.c_str(), th.primary, th.on_primary);

  int dy = hero.bottom() + int(u(20));
  const auto meta_row = [&](const char* k, const std::string& v) {
    c.text(small_f, detail.x + dp, dy, k, th.text_secondary, sp);
    const std::string fv = fit_text(body_f, v, float(detail.w - 2 * dp - int(u(54))));
    c.text(body_f, detail.right() - dp - body_f.measure(fv.c_str()), dy, fv.c_str(), th.text);
    dy += int(u(22));
    c.hline(detail.x + dp, detail.right() - dp, dy - int(u(10)), th.outline_var);
  };
  meta_row("KEY", d_key);
  meta_row("TRACKS", d_trk);
  meta_row("CLIPS", d_clp);

  // Primary CTA pill at bottom of detail sidebar.
  const Rect cta{detail.x + dp, detail.bottom() - int(u(40)), detail.w - 2 * dp, int(u(28))};
  draw_m3_chip(c, h_f, cta, d_cta.c_str(), th.primary, th.on_primary, sp);
  if (startup_.tab == 0 || startup_.tab == 1) {
    const Rect sec{detail.x + dp, cta.y - int(u(26)), detail.w - 2 * dp, int(u(20))};
    draw_m3_chip(c, small_f, sec, "Y: DUPLICATE  /  X: MENU", th.surface_high, th.text_secondary);
  } else if (startup_.tab == 2) {
    const Rect sec{detail.x + dp, cta.y - int(u(26)), detail.w - 2 * dp, int(u(20))};
    draw_m3_chip(c, small_f, sec, "L/R OR Y: DEMO/STARTER", th.surface_high, th.text_secondary);
  }
}

}  // namespace twill
