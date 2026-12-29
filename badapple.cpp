// to make the Bad Apple video
// the orig video: https://www.youtube.com/watch?v=P9EZy8ZzlVU
// making of: https://www.youtube.com/watch?v=NGixk6jVVNM

// The original version worked only with the video above. Other inputs, the GPU version, soft cuts, and the options
// other than -badapple-i, -seg, -seg-info, -scale, -flags and -states were added in 2026; see CHANGES.md and
// docs/bad-apple.md. Finding the regions and cutting them is now in regions.cpp.

// to render all segments in parallel: (you need ../bad-apple.mkv of size 480x360, 6572 frames)
// for s in {0..17}
// do ./nconf -badapple-flags 4 -badapple-seg $s &
// done
// for s in {0..17}
// do wait
// done

#include <sys/wait.h>
#include <csignal>
#include <future>
#include <mutex>

namespace nconf {

int badapple_flags;

int read_all(int fd, void *buf, int cnt) {
  char *cbuf = (char*) buf;
  while(cnt > 0) {
    int qt = read(fd, cbuf, cnt);
    if(qt <= 0) break;
    cbuf += qt;
    cnt -= qt;
    }
  return cnt;
  }

// the input video
string badapple_input = "../bad-apple.mkv";
int orig_sx = 480;
int orig_sy = 360;
string badapple_fps = "30";

// options of ffmpeg for creating the output
string badapple_encode = "-pix_fmt yuv420p -codec:v libx264";

// where to load the state from before the first frame, and where to save it after the last one
string badapple_load, badapple_save;

// the output is larger than the input by this factor
double badapple_scale = 1;

// GPU only: Regions which are not cut are still divided into parts in the same way, using this ratio. The parts are
// moved independently, and the image is bent a bit between them. 0 = do not divide
ld badapple_soft_ratio = 0;

// CPU only: regions are still cut, whatever the ratio is, if some points have the band coordinate larger than this,
// because ld is not precise enough there
const ld max_depth = 33;

// Every progress_interval seconds, print what is done to stderr. This is done by a separate thread, so we can also see
// where the program is stuck, if it is. progress_end is the end of the whole video, if this is only a part of it.
int progress_interval = 0, progress_end = 0;

// GPU only: if nothing is finished for this many seconds, exit with the code stuck_exit_code, so that the script can try
// again; 0 = wait forever
int stuck_limit = 0;
const int stuck_exit_code = 3;

// the processes running ffmpeg; each of them is in its own process group
int input_process = 0, output_process = 0;

struct progress_data {
  std::mutex lock;
  int from, to, frame;
  bool finished = false;
  string last_stage;
  std::chrono::steady_clock::time_point start, frame_start, stage_time;
  } progress;

void report_stage(const char *what) {
  std::lock_guard<std::mutex> g(progress.lock);
  progress.last_stage = what;
  progress.stage_time = std::chrono::steady_clock::now();
  // so that the log shows where we are
  fflush(stdout);
  }

string nice_time(double seconds) {
  int s = seconds;
  char buf[64];
  if(s < 120) sprintf(buf, "%d s", s);
  else if(s < 7200) sprintf(buf, "%d min", s / 60);
  else sprintf(buf, "%d h %d min", s / 3600, s / 60 % 60);
  return buf;
  }

void progress_thread() {
  // the time when the computer was asleep does not count here
  double idle = 0, waiting = 0;
  auto last = std::chrono::steady_clock::now(), last_stage_time = last;
  while(true) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::lock_guard<std::mutex> g(progress.lock);
    auto& p = progress;
    if(p.finished) return;
    auto now = std::chrono::steady_clock::now();
    auto since = [&] (std::chrono::steady_clock::time_point t) { return std::chrono::duration<double>(now - t).count(); };
    double passed = min(since(last), 2.);
    last = now;
    waiting += passed; idle += passed;
    if(p.stage_time != last_stage_time) last_stage_time = p.stage_time, idle = 0;
    if(stuck_limit && idle > stuck_limit) {
      fprintf(stderr, "stuck in frame %d: nothing done for %s after '%s'\n",
        p.frame, nice_time(idle).c_str(), p.last_stage.c_str());
      if(input_process > 0) kill(-input_process, SIGKILL);
      if(output_process > 0) kill(-output_process, SIGKILL);
      _exit(stuck_exit_code);
      }
    if(waiting < progress_interval) continue;
    waiting = 0;
    
    char clock[16];
    time_t t = time(nullptr);
    strftime(clock, sizeof(clock), "%H:%M:%S", localtime(&t));
    int done = p.frame - p.from, end = max(p.to, progress_end);
    string s = string(clock) + " frame " + std::to_string(p.frame) + ", " + std::to_string(done)
      + " of " + std::to_string(p.to - p.from) + " done";
    if(done) {
      double speed = std::chrono::duration<double>(p.frame_start - p.start).count() / done;
      char buf[64];
      sprintf(buf, " (%.1f%%), %.1f s per frame, ", done * 100. / (p.to - p.from), speed);
      s += buf + nice_time(max(0., speed * (p.to - p.frame) - since(p.frame_start))) + " left";
      if(end > p.to) s += ", " + nice_time(speed * (end - p.frame)) + " for the whole video";
      }
    if(idle > 60) s += "; nothing new for " + nice_time(idle) + " after '" + p.last_stage + "'";
    fprintf(stderr, "%s\n", s.c_str());
    }
  }

// how long the parts of processing a frame take
std::map<string, double> stage_times;

// add the time since the last call to the given stage
void stage_done(const char *what) {
  static auto last = std::chrono::steady_clock::now();
  auto now = std::chrono::steady_clock::now();
  if(what) stage_times[what] += std::chrono::duration<double>(now - last).count();
  last = now;
  if(progress_interval) report_stage(what ? what : "reading the frame");
  }

// save every frame as testing*.png too
bool badapple_png = true;

// windy = black
bitmap bblack, bwhite, bout, bblack1;

vector2<cpoint> last_points, next_points;

// a frame of the input, with its regions
struct prepared_frame {
  bool missing = false;       // the input has already ended
  vector<color> input;        // before scaling
  vector<color> colors;       // for every pixel of the output
  region_finder finder;
  double reading = 0, finding = 0;
  
  void prepare(int fd, const vector<cut_line>& previous) {
    auto start = std::chrono::steady_clock::now();
    auto passed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
    bool same = SX == orig_sx && SY == orig_sy;
    auto& to = same ? colors : input;
    to.resize(orig_sx * (size_t) orig_sy);
    if(read_all(fd, to.data(), 4 * orig_sx * orig_sy)) { missing = true; return; }
    if(!same) {
      colors.resize(SX * (size_t) SY);
      for(int y=0; y<SY; y++) for(int x=0; x<SX; x++)
        colors[y * (size_t) SX + x] = input[int((y+.5) / badapple_scale) * (size_t) orig_sx + int((x+.5) / badapple_scale)];
      }
    reading = passed();
    finder.start(colors, previous);
    finding = passed() - reading;
    }
  };

// the one which is being processed now
prepared_frame *current_frame;

vector2<color> opixels;

color& ipixels_scaled(int x, int y) { return current_frame->colors[y * (size_t) SX + x]; }

// the GPU version does everything in a different way, not only the solving
bool use_gpu() { return solver == solver_type::gpu; }

bool prepare_for_mapping(const vector<ipoint> pixels) {
   sides.clear();
   create_side(stype::standard);
   for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) pts[y][x].type = ptype::outside;

  for(auto p: pixels)
    pts[p].type = ptype::inside;

  auto ab = all_boundary(pts);
  
  if(ab.empty()) {
    printf("ab is empty\n");
    return false;
    }

  auto [end1, end2] = farthest_pair(ab);
  
  auto [axy1, ad] = ab[end1];
  auto [bxy1, bd] = ab[end2];
  
  split_boundary(pts, axy1, bxy1, bd^2);
  return true;
  }

vector<ipoint> choose_best(const vector<ipoint> origpixels) {
  auto& si = cside();
  printf("choosing best points\n");
  auto bad_of = [&] (cpoint p) {
    p[1] *= 2; p[1] -= 1;
    return p[1] * p[1] + pow((p[0] - si.xcenter) / si.cscale[0], 2) / 2;
    };
  
  // the number of points should not depend on the resolution
  int step = int(8 * size_factor() + .5);
  // but small regions need more
  if(isize(origpixels) < 100 * size_factor() * size_factor()) step = max(1, min(step, int(sqrt(origpixels.size() / 30.))));

  vector<ipoint> mpixels;
  for(auto p: origpixels) if(p.x % step == 0 && p.y % step == 0) mpixels.push_back(p);
  
  sort(mpixels.begin(), mpixels.end(), [&] (ipoint px, ipoint py) {
    ld bad_x = bad_of(pts[px].x);
    ld bad_y = bad_of(pts[py].x);
    return bad_x < bad_y;
    });

  mpixels.resize((mpixels.size() + 2)/ 3);
  
  return mpixels;
  }

void draw_shift(const vector<ipoint> pixels, const vector<ipoint> mpixels, int iter) {
  auto& si = cside();
  if(!screen.s) return;
  string tit = title + " iteration " + std::to_string(iter);
  SDL_WM_SetCaption(tit.c_str(), 0);

  for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) {
    cpoint pt = last_points[y][x];
    cpoint pm = (cpoint{1, 1} + pt) * (si.img.s->h / 2);
    screen[y][x] = 0xFF000000;
    part(screen[y][x], 0) = part(bblack1[pm[1]][pm[0]], 0) / 2;
    part(screen[y][x], 1) = part(bblack1[pm[1]][pm[0]], 1) / 2;
    }
    
  for(auto pi: pixels) {
    ld xval = 0, yval = 0;
    int siid = 0;
    auto dc = band_to_disk(pi.x, pi.y, si, siid, xval, yval, false);
    cpoint pm = (cpoint{1, 1} + dc) * (si.img.s->h / 2);
    auto pix = bblack1[pm[1]][pm[0]];
    part(screen[pi], 2) = part(pix, 2);
    }

  for(auto pi: mpixels) {
    ld xval = 0, yval = 0;
    int siid = 0;
    auto dc = band_to_disk(pi.x, pi.y, si, siid, xval, yval, false);
    auto dch = disk_to_hyper(dc);
    ld bestdist = 0.2;
    auto mem = disk_to_hyper(last_points[pi.y][pi.x]);

    ld dist = dch[2] * mem[2] - dch[0] * mem[0] - dch[1] * mem[1] - 1;
    if(dist < bestdist) bestdist = dist;
    
    screen[pi.y][pi.x] = 0xFF00FF00 + 0xFF01 * int(dist * 255 * 5);
    screen[pi.y+1][pi.x] = 0xFF00FF00 + 0xFF01 * int(dist * 255 * 5);
    screen[pi.y-1][pi.x] = 0xFF00FF00 + 0xFF01 * int(dist * 255 * 5);
    screen[pi.y][pi.x+1] = 0xFF00FF00 + 0xFF01 * int(dist * 255 * 5);
    screen[pi.y][pi.x-1] = 0xFF00FF00 + 0xFF01 * int(dist * 255 * 5);
    }
  
  screen.draw();
  if(states_to_video) {
    for(int y=0; y<SY; y++)
      write(video_out, &screen[y][0], 4 * SX);
    }
  }

shift_data choose_best_shift(const vector<ipoint> pixels, const vector<ipoint> mpixels, ld per) {
  auto& si = cside();
  shift_data best_shift;
  ld best_dist = 1e8;
  
  auto eps = [&] () { return (rand() % 1000 - 499.5) / 1000; };
  
  best_shift.px = best_shift.py = best_shift.ps = 0;

  if(badapple_flags & 1) return best_shift;  
  
  int iter = 20000;
  int iter1 = 12000;
  
  for(int att=0; att<iter; att++) {
    cshift = best_shift;
    ld dv = 1;
    if(att > iter1) dv = exp((att - iter1) * 6. / (iter - iter1));
    if(att < iter1) cshift.px = cshift.py = cshift.ps = 0;
    if(att < iter1 || (att & 1)) {
      cshift.px += per * eps() / dv;
      cshift.py += per * eps() / dv;
      }
    cshift.ps += M_PI * eps() / dv;
    ld total_dist = 0;
    for(auto pi: mpixels) {
      ld xval = 0, yval = 0;
      int siid = 0;
      auto dc = band_to_disk(pi.x, pi.y, si, siid, xval, yval, false);
      auto dch = disk_to_hyper(dc);
      ld bestdist = 1;
      auto mem = disk_to_hyper(last_points[pi.y][pi.x]);

      ld dist = dch[2] * mem[2] - dch[0] * mem[0] - dch[1] * mem[1] - 1;
      if(dist < bestdist) bestdist = dist;
      // printf("** %Lf,%Lf,%Lf vs %Lf,%Lf,%Lf = %Lf [%Lf,%Lf]\n", dch[0], dch[1], dch[2], mem[0], mem[1], mem[2], dist, dc[0], dc[1]);
      
      if(0) for(auto per: si.period_matrices) {
        auto mem1 = mul(per, mem);
        ld dist = dch[2] * mem1[2] - dch[0] * mem1[0] - dch[1] * mem1[1] - 1;
        // if(qty < 10 && qty1 < 3) printf("   %Lf,%Lf,%Lf vs %Lf,%Lf,%Lf = %Lf\n", dch[0], dch[1], dch[2], mem1[0], mem1[1], mem1[2], dist);
        if(dist < bestdist) bestdist = dist;
        }
      total_dist += bestdist;
      }

    if(badapple_flags & 2) draw_shift(pixels, mpixels, att);

    if(total_dist < best_dist) {
      printf("#%3d : for %Lf,%Lf,%Lf obtained %Lf/%d\n", att, cshift.px, cshift.py, cshift.ps, total_dist, int(mpixels.size()));
      best_dist = total_dist; best_shift = cshift;
      
      if(badapple_flags & 4) draw_shift(pixels, mpixels, att);
      }

    }

  printf("WON: %Lf,%Lf,%Lf\n", best_shift.px, best_shift.py, best_shift.ps);
  return best_shift;
  }

int next_region;

// returns false if the region should be cut because it is too deep (only if can_cut)
bool process_after_split(const vector<ipoint> origpixels, int s, bool can_cut) {
  auto pixels = origpixels;

  string t = title;
  next_region++;
  title = title + " region "  + std::to_string(next_region);

  if(!prepare_for_mapping(pixels)) { title = t; return true; }
  computemap(pts);
  
  ld depth = 0;
  for(auto xy: pixels) if(pts[xy].type == ptype::inside) {
    ld y = abs(unband(pts[xy].x, cside(), 0).second);
    if(!(y <= depth)) depth = isnan(y) ? HUGE_VAL : y;
    }
  printf("depth: %Lf\n", depth);
  if(can_cut && depth > max_depth) { title = t; return false; }
  
  if(badapple_scale <= .5) {
    for(int y=0; y<SY; y++) {
      printf("\"");
      for(int x=0; x<SX; x++)
        printf("%d", int(pts[y][x].type));
      printf("\",\n");
      }
    }

  printf("measuring\n");
  bool mea = measure(cside());
  if(!mea) {
    printf("failed\n");
    for(auto pi: pixels) 
      opixels[pi.y][pi.x] = ipixels_scaled(pi.x, pi.y);
    title = t;
    return true;
    }
  
  auto& pattern = s ? bwhite : bblack;        
  auto& si = cside();
  si.img = std::move(pattern);
  ld per = si.period_unit * 3;
  // si.period = si.period_unit * (s ? 6 : 9);
  si.period_unit = zebra_period, si.period_matrices = zebra_matrices;
          
  auto mpixels = choose_best(origpixels);
  
  use_shift = true;
  cshift = choose_best_shift(origpixels, mpixels, per);

  // when drawing, we also interpolate with the points in the boundary; they have no coordinates, so take them
  // from inside (preferably not from a diagonal neighbor)
  for(bool diagonal: {true, false})
    for(auto xy: pixels) if(pts[xy].type == ptype::inside) for(int d=0; d<4; d++) {
      auto& p2 = pts[xy + dv[d] + (diagonal ? dv[(d+1)&3] : ipoint(0, 0))];
      if(!inner(p2.type)) p2.x = pts[xy].x;
      }

  printf("drawing\n");
  for(auto xy: pixels) {
    // the pixels skipped below would show what was there in the previous frames
    bout[xy.y][xy.x] = ipixels_scaled(xy.x, xy.y);
    if(pts[xy].type == ptype::outside) continue;
    if(pts[xy+ipoint{1,0}].type == ptype::outside) continue;
    if(pts[xy+ipoint{0,1}].type == ptype::outside) continue;
    if(pts[xy+ipoint{1,1}].type == ptype::outside) continue;

    int px = xy.x, py = xy.y;
    
    int qty = 4;
    
    int ps[4];
    for(int p=0; p<4; p++) ps[p] = 0;
    
    auto rec = pts[xy].x;

    for(int a=0; a<qty; a++)
    for(int b=0; b<qty; b++) {
      cpoint c = (pts[py][px].x * (qty-a) * (qty-b) + 
                  pts[py][px+1].x * a * (qty-b) + 
                  pts[py+1][px].x * (qty-a) * b +
                  pts[py+1][px+1].x * a * b) / qty / qty;
      pts[xy].x = c;
      ld xval = 0, yval = 0;
      int tsiid = 0;
      auto dc = band_to_disk(px, py, si, tsiid, xval, yval);
      color co = si.img[dc[1]][dc[0]];
      for(int p=0; p<4; p++) ps[p] += part(co, p);
      }
    
    pts[xy].x = rec;

    for(int p=0; p<4; p++) part(bout[py][px], p) = (ps[p] + qty*qty/2) / qty / qty;
    }
  
  // draw(bout);
  pattern = std::move(si.img);
  
  for(auto pi: pixels) {
    ld xval = 0, yval = 0;
    int siid = 0;
    auto dc = band_to_disk(pi.x, pi.y, si, siid, xval, yval, false);
    next_points[pi.y][pi.x] = dc;
    }

  for(auto pi: pixels) opixels[pi.y][pi.x] = bout[pi.y][pi.x];
  
  if(0) for(auto pi: mpixels) opixels[pi.y][pi.x] = 0xFFFF0000;
  
  if(0) for(auto pi: pixels) if(pi.x % 2 == 0 && pi.y % 2 == 0) {
    ld xval = 0, yval = 0;
    int siid = 0;
    auto dc = band_to_disk(pi.x, pi.y, si, siid, xval, yval, false);
    auto dch = disk_to_hyper(dc);
    ld bestdist = 0.2;
    auto mem = disk_to_hyper(last_points[pi.y][pi.x]);

    ld dist = dch[2] * mem[2] - dch[0] * mem[0] - dch[1] * mem[1] - 1;
    if(dist < bestdist) bestdist = dist;
    
    opixels[pi.y][pi.x] = 0xFF00FF00 + 0xFF00 * int(dist * 255 * 5);
    }
  
  title = t;
  return true;
  }

// the cuts made in the last frame
vector<cut_line> last_lines;

void show_log(region_finder& finder) {
  fputs(finder.log.c_str(), stdout);
  finder.log = "";
  }

// the CPU version
void process_frame() {
  next_region = 0;
  auto& finder = current_frame->finder;
  for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) opixels[y][x] = ipixels_scaled(x, y);
  
  // some of them could be cut, and then we get new ones at the end
  for(int i=0; i<isize(finder.regions); ) {
    show_log(finder);
    auto& R = finder.regions[i];
    vector<ipoint> pixels;
    finder.for_pixels(R, [&] (ipoint p) { pixels.push_back(p); });
    if(process_after_split(pixels, R.s, R.can_cut)) { i++; continue; }
    printf("too deep, needs to be cut\n");
    finder.cut_anywhere(R);
    finder.regions.erase(finder.regions.begin() + i);
    finder.find_regions();
    }

  last_points = next_points;
  }

#if CAP_GPU
// --- the GPU version: all the regions of a frame are mapped together ---

// the ends of a cut; the parts are separated by the bottom or right edges of its pixels
struct soft_cut { ipoint a, b; int s; };

// the soft cuts used in the previous frame, and in this one
vector<soft_cut> last_cuts, next_cuts;

ipoint middle(const soft_cut& c) { return ipoint((c.a.x + c.b.x) / 2, (c.a.y + c.b.y) / 2); }
int length(const soft_cut& c) { return abs(c.a.x - c.b.x) + abs(c.a.y - c.b.y) + 1; }

// Divide a region into parts, using the same rule as for the ordinary cuts; 'outer' and 'facing' are explained in
// found_region.
vector<soft_cut> find_soft_cuts(const vector<pair<ipoint, int>>& outer, const vector<array<int, 3>>& facing, int s) {
  vector<soft_cut> res;
  if(!badapple_soft_ratio) return res;
  // cuts similar to the ones in the previous frame are better, so that they do not appear and disappear all the time
  const ld bonus = 1.5;
  
  struct candidate { int i, j; ld len, factor; };
  vector<candidate> cand;
  for(auto& f: facing) {
    soft_cut c{outer[f[0]].first, outer[f[1]].first, s};
    auto m = middle(c);
    ld len = length(c), factor = 1;
    for(auto& l: last_cuts) if(l.s == s) {
      auto m1 = middle(l);
      if(abs(m.x - m1.x) + abs(m.y - m1.y) < len/2) factor = bonus;
      }
    cand.push_back({f[0], f[1], len, factor});
    }
  
  // The boundary of a part consists of the indices in outer, in order, and of cuts. Here, prev[i] is the length of the
  // cut before i, if any.
  struct part { vector<int> ids; vector<candidate> cand; };
  vector<int> position(outer.size(), -1);
  vector<ld> prev(outer.size(), 0);
  vector<part> parts(1);
  for(int i=0; i<int(outer.size()); i++) parts[0].ids.push_back(i);
  parts[0].cand = std::move(cand);

  while(parts.size()) {
    auto P = std::move(parts.back()); parts.pop_back();
    ld total = 0;
    vector<ld> at;
    for(int i: P.ids) { total += prev[i]; position[i] = at.size(); at.push_back(total); total++; }
    ld best = 1 / badapple_soft_ratio;
    const candidate *chosen = nullptr;
    for(auto& c: P.cand) {
      ld d = abs(at[position[c.i]] - at[position[c.j]]);
      d = min(d, total - d);
      if(d > 0 && c.len < best * d * c.factor) best = c.len / d / c.factor, chosen = &c;
      }
    if(chosen) {
      int i = min(position[chosen->i], position[chosen->j]), j = max(position[chosen->i], position[chosen->j]);
      part Q, R;
      for(int k=0; k<int(P.ids.size()); k++) (k >= i && k < j ? Q : R).ids.push_back(P.ids[k]);
      for(auto& c: P.cand) {
        auto in_q = [&] (int t) { return position[t] >= i && position[t] < j; };
        if(&c != chosen && in_q(c.i) == in_q(c.j)) (in_q(c.i) ? Q : R).cand.push_back(c);
        }
      res.push_back({outer[chosen->i].first, outer[chosen->j].first, s});
      ld gap_i = prev[P.ids[i]], gap_j = prev[P.ids[j]];
      prev[P.ids[i]] = chosen->len + gap_j;
      prev[P.ids[j]] = chosen->len + gap_i;
      if(Q.ids.size()) parts.push_back(std::move(Q));
      if(R.ids.size()) parts.push_back(std::move(R));
      }
    }
  return res;
  }

// The i-th one describes the same region as regions[i] of region_finder and of gpu::renderer. There are three descriptions
// because finding the regions does not depend on the GPU, and the renderer does not know what the regions are used for.
struct gpu_region {
  int s;
  int ends[2];                // the ends of the band, as indices in outer
  ipoint corners[2];          // and the pixels outside of them
  int parts;                  // the number of parts separated by the soft cuts
  vector<soft_cut> cuts;
  // the ranges in sampled_points: some points used to find the center, and the lattice
  int first_sample, samples, first_lattice, lattice, first_place;
  };

// the isometries which do not change the images, up to the periods
vector<transmatrix> symmetries;

// The images are periodic, but they usually have more symmetries. Here we check the orientation-preserving symmetries of
// the {7,3} tiling, which the periods of the zebra pattern belong to.
void find_symmetries() {
  static const ld pi = acos(ld(-1));
  symmetries = { xpush(0) };
  ld halfway = std::acosh(std::cos(pi/3) / std::sin(pi/7));
  vector<transmatrix> generators = { spin(2*pi/7), mul(xpush(2*halfway), spin(pi)) };
  auto same = [] (const transmatrix& A, const transmatrix& B) {
    // is A * inverse(B) one of the periods?
    auto C = reperiod(mul(A, inverse(B)), zebra_matrices);
    for(int i=0; i<9; i++) if(abs(C[i] - (i % 4 ? 0 : 1)) > 1e-3) return false;
    return true;
    };
  for(int i=0; i<int(symmetries.size()); i++) for(auto& G: generators) {
    auto T = reperiod(mul(symmetries[i], G), zebra_matrices);
    fixmatrix(T);
    bool known = false;
    for(auto& S: symmetries) if(same(T, S)) { known = true; break; }
    if(!known) symmetries.push_back(T);
    if(symmetries.size() > 2000) { symmetries = { xpush(0) }; return; }
    }
  
  // the average color around the given point
  auto look = [] (bitmap& b, const hyperpoint& h0, int p) {
    auto h = hyper_to_disk(reperiod(h0, zebra_matrices));
    ld size = b.s->h / 2., total = 0;
    for(int y=-2; y<=2; y++) for(int x=-2; x<=2; x++) {
      int px = int((1 + h[0]) * size + x * size / 1000), py = int((1 + h[1]) * size + y * size / 1000);
      total += part(b[max(0, min(b.s->h-1, py))][max(0, min(b.s->w-1, px))], p);
      }
    return total / 25;
    };
  vector<hyperpoint> samples;
  for(int i=0; i<500; i++) {
    ld a = i * 2.399963, r = std::acosh(1 + 5.7 * (i + .5) / 500);
    samples.push_back({std::sinh(r) * std::cos(a), std::sinh(r) * std::sin(a), std::cosh(r)});
    }
  int all = symmetries.size(), at = 1;
  auto compare = [&] (const transmatrix& T, int shift) {
    ld res = 0;
    for(auto b: {&bblack, &bwhite}) for(int i=0; i<500; i++) for(int p=0; p<3; p++)
      res += abs(look(*b, samples[i], p) - look(*b, mul(T, samples[(i + shift) % 500]), p));
    return res;
    };
  // this is how different they are when T is not a symmetry
  ld different = compare(symmetries[0], 7);
  for(int i=1; i<all; i++) if(compare(symmetries[i], 0) < different * .25) symmetries[at++] = symmetries[i];
  symmetries.resize(at);
  printf("symmetries of the images: %d of %d\n", at, all);
  }

gpu::renderer *gpu_renderer;
vector<gpu_region> gpu_regions, last_regions;     // in this frame, and in the last one
// which part of its region every point belongs to; empty if there are no soft cuts
vector<int> gpu_part_of;

// We need the previous locations only for the pixels with both coordinates divisible by lattice_step. Large regions do not
// need all of them to align the image, only every coarse_lattice-th one in each direction.
int lattice_step;
const int coarse_lattice = 4;
// the locations of these pixels in the hyperbolic plane, in the last frame and in this one
vector2<hyperpoint> last_lattice, next_lattice;

void gpu_init() {
  gpu_renderer = new gpu::renderer;
  gpu_renderer->set_periods(zebra_matrices);
  gpu_renderer->set_image(0, bblack);
  gpu_renderer->set_image(1, bwhite);
  lattice_step = max(1, int(8 * size_factor() / coarse_lattice + .5));
  last_lattice.resize2(SX / lattice_step + 1, SY / lattice_step + 1);
  for(auto& row: last_lattice) for(auto& p: row) p = {0, 0, 1};
  next_lattice = last_lattice;
  if(badapple_soft_ratio) find_symmetries();
  }

// find the parts of the given region
void find_parts(gpu_region& r, region_finder& finder, const found_region& R, int first) {
  r.parts = 1;
  r.cuts = find_soft_cuts(R.outer, R.facing, R.s);
  gpu_part_of.resize(first + R.size, 0);
  if(r.cuts.empty()) return;

  // the numbers of the pixels of this region
  static vector2<int> gpu_ids;
  gpu_ids.resize2(SX, SY);
  vector<ipoint> points;
  finder.for_pixels(R, [&] (ipoint p) { gpu_ids[p] = size(points); points.push_back(p); });
  auto neighbor = [&] (int i, int d) { auto p = points[i] + dv[d]; return finder.at(p) == R.s ? gpu_ids[p] : -1; };
  int qty = size(points);

  // directions in which we cannot go: 1 = right, 2 = down
  vector<char> blocked(qty, 0);
  for(auto& c: r.cuts) {
    ipoint lo(min(c.a.x, c.b.x), min(c.a.y, c.b.y)), hi(max(c.a.x, c.b.x), max(c.a.y, c.b.y));
    // the direction of the cut is not known if it consists of one pixel, but then it is not needed
    for(int y=lo.y; y<=hi.y; y++) for(int x=lo.x; x<=hi.x; x++) blocked[gpu_ids[y][x]] |= lo.x == hi.x ? 1 : 2;
    }
  vector<int> up(qty);
  for(int i=0; i<qty; i++) up[i] = i;
  auto root = [] (vector<int>& up, int i) { while(up[i] != i) i = up[i] = up[up[i]]; return i; };
  for(int i=0; i<qty; i++) for(int d: {0, 3}) {
    int k = neighbor(i, d);
    if(k < 0 || (blocked[i] & (d ? 2 : 1))) continue;
    int a = root(up, i), b = root(up, k);
    if(a != b) up[max(a, b)] = min(a, b);
    }
  int parts = 0;
  vector<int> lattice_points;
  for(int i=0; i<qty; i++) {
    int& p = gpu_part_of[first+i];
    // the roots are the first points
    if(up[i] == i) p = parts++, lattice_points.push_back(0);
    else p = gpu_part_of[first + up[i]];
    auto xy = points[i];
    const int step = lattice_step * coarse_lattice;
    if(xy.x % step == 0 && xy.y % step == 0) lattice_points[p]++;
    }

  // parts containing almost no lattice points cannot be aligned, so remove cuts, and join the parts
  vector<int> joined(parts);
  for(int i=0; i<parts; i++) joined[i] = i;
  while(r.cuts.size()) {
    int worst = -1, worst_points = 6, wa = 0, wb = 0;
    for(int i=0; i<int(r.cuts.size()); i++) {
      int k = gpu_ids[middle(r.cuts[i])], k2 = neighbor(k, r.cuts[i].a.x == r.cuts[i].b.x ? 0 : 3);
      int a = root(joined, gpu_part_of[first+k]), b = k2 < 0 ? a : root(joined, gpu_part_of[first+k2]);
      int q = a == b ? -1 : min(lattice_points[a], lattice_points[b]);
      if(q < worst_points) worst = i, worst_points = q, wa = a, wb = b;
      }
    if(worst < 0) break;
    r.cuts.erase(r.cuts.begin() + worst);
    if(wa != wb) joined[max(wa, wb)] = min(wa, wb), lattice_points[min(wa, wb)] += lattice_points[max(wa, wb)];
    }
  
  // no cuts left, so there may be some separated tiny parts, but they do not matter
  if(r.cuts.empty()) {
    std::fill(gpu_part_of.begin() + first, gpu_part_of.end(), 0);
    return;
    }
  vector<int> number(parts);
  r.parts = 0;
  for(int i=0; i<parts; i++) { int a = root(joined, i); number[i] = a == i ? r.parts++ : number[a]; }
  if(r.parts < parts) for(int k=first; k<first+qty; k++) gpu_part_of[k] = number[gpu_part_of[k]];
  }

// Choose the ends of the band: the pixels which are the farthest from each other, among the ones just outside of the region.
// Then the boundary is divided into the bottom, from the right end to the left end, and the top. This does the same as
// split_boundary, and adds the results to 'boundary', in the format used by the GPU.
void gpu_find_ends(gpu_region& r, region_finder& finder, const found_region& R, vector<int>& boundary) {
  auto& outer = R.outer;
  int os = size(outer);
  vector<char> outside(os);
  int lo = INT_MAX, hi = 0;
  for(int i=0; i<os; i++) if((outside[i] = finder.leads_outside(outer[i]))) {
    int y = outer[i].first.y + dv[outer[i].second].y;
    lo = min(lo, y); hi = max(hi, y);
    }
  // only the first and the last one in every row could be the farthest
  vector<pair<int, int>> range(hi - lo + 1, {INT_MAX, -1});
  for(int i=0; i<os; i++) if(outside[i]) {
    auto p = outer[i].first + dv[outer[i].second];
    auto& a = range[p.y - lo];
    a.first = min(a.first, p.x); a.second = max(a.second, p.x);
    }
  vector<tuple<ipoint, int>> ab;
  for(int i=0; i<os; i++) if(outside[i]) {
    auto p = outer[i].first + dv[outer[i].second];
    if(p.x == range[p.y - lo].first || p.x == range[p.y - lo].second) ab.emplace_back(p, outer[i].second ^ 2);
    }
  sort(ab.begin(), ab.end());
  auto [end1, end2] = farthest_pair(ab);
  auto& corners = r.corners;
  int z = 0;
  for(int e: {end1, end2}) {
    auto [p, d] = ab[e];
    corners[z] = p;
    r.ends[z] = std::find(outer.begin(), outer.end(), direction_at(p + dv[d], d^2)) - outer.begin();
    z++;
    }
  
  // the same as AT_BOTTOM etc. in gpu_kernels.cpp, without the sign
  const int bottom = 2, top = 3, left_end = 4, right_end = 5;
  int phase = bottom;
  for(int j=0; j<os; j++) {
    int i = (r.ends[1] + j) % os;
    if(!outside[i]) continue;
    auto p = outer[i].first;
    auto q = p + dv[outer[i].second];
    int type = phase;
    if(q == corners[1]) type = right_end;
    else if(q == corners[0]) type = left_end, phase = top;
    boundary.push_back(p.y * SX + p.x);
    boundary.push_back(outer[i].second + 4 * type);
    }
  }

// send all the regions to the GPU
void gpu_prepare_regions(region_finder& finder) {
  auto& R = *gpu_renderer;
  gpu_regions.clear(); R.regions.clear(); gpu_part_of.clear();
  vector<int> runs, boundary;
  int N = 0;
  for(auto& f: finder.regions) {
    gpu_region r;
    r.s = f.s;
    gpu_find_ends(r, finder, f, boundary);
    r.parts = 1;
    if(badapple_soft_ratio) find_parts(r, finder, f, N);
    gpu_regions.push_back(std::move(r));
    gpu::renderer::region reg;
    reg.first = N; reg.qty = f.size;
    // The solution should be similar to the one in the last frame if the ends are in the same places. There is no need to be
    // careful: if we are wrong, this just takes a bit longer.
    long long best = 1ll << 60;
    auto& c = gpu_regions.back().corners;
    for(auto& l: last_regions) if(l.s == f.s) for(int z: {0, 1}) {
      auto d = max(sqdist(c[0], l.corners[z]), sqdist(c[1], l.corners[!z]));
      if(d < best) best = d, reg.seed = z;
      }
    if(best > sqdist(c[0], c[1]) / 16) reg.seed = -1;
    R.regions.push_back(reg);
    N += f.size;
    }
  bool any_cuts = false;
  for(auto& r: gpu_regions) if(r.parts > 1) any_cuts = true;
  if(!any_cuts) gpu_part_of.clear();
  // short ones, so that the threads of the GPU have a similar amount of work
  const int longest = 256;
  for(auto& r: finder.region_runs) for(int x=r.x0; x<r.x1; x+=longest)
    for(int v: {r.y * SX + x, min(longest, r.x1 - x), r.id + x - r.x0}) runs.push_back(v);
  R.solver.prepare(N, runs, boundary);
  }

// a point of the lattice, in band coordinates; 'size' is the number of pixels per hyperbolic unit
struct lattice_point { ipoint p; ld x, y, size; };

// xpush and ypush compute only in double precision
transmatrix precise_xpush(ld a) { return { std::cosh(a), 0, std::sinh(a), 0, 1, 0, std::sinh(a), 0, std::cosh(a) }; }
transmatrix precise_ypush(ld a) { return { 1, 0, 0, 0, std::cosh(a), std::sinh(a), 0, std::sinh(a), std::cosh(a) }; }

// the isometry which moves the center to h, and direction 0 towards h2
transmatrix frame_at(const hyperpoint& h, const hyperpoint& h2) {
  auto push_to = [] (const hyperpoint& h) {
    ld r = asinh(std::hypot(h[0], h[1])), a = std::atan2(h[1], h[0]);
    return mul(spin(-a), mul(precise_xpush(r), spin(a)));
    };
  auto T = push_to(h);
  auto back = push_to(hyperpoint{-h[0], -h[1], h[2]});
  auto d = mul(back, h2);
  return mul(T, spin(-std::atan2(d[1], d[0])));
  }

// The frame at a point of the lattice is the isometry which moves the center there, and direction 0 to the one parallel
// to the axis of the band. These functions tell how the whole band is moved, given what happens to the frame, and the
// other way around.
transmatrix band_from_frame(transmatrix M, const lattice_point& a) {
  auto go = [&] (const transmatrix& T) { M = mul(M, T); fixmatrix(M); M = reperiod(M, zebra_matrices); };
  for(ld y = a.y; y; ) { ld step = max<ld>(-far_step, min(far_step, y)); go(precise_ypush(-step)); y -= step; }
  for(ld x = a.x; x; ) { ld step = max<ld>(-far_step, min(far_step, x)); go(precise_xpush(-step)); x -= step; }
  return M;
  }

transmatrix frame_from_band(transmatrix M, const lattice_point& a) {
  auto go = [&] (const transmatrix& T) { M = mul(M, T); fixmatrix(M); M = reperiod(M, zebra_matrices); };
  for(ld x = a.x; x; ) { ld step = max<ld>(-far_step, min(far_step, x)); go(precise_xpush(step)); x -= step; }
  for(ld y = a.y; y; ) { ld step = max<ld>(-far_step, min(far_step, y)); go(precise_ypush(step)); y -= step; }
  return M;
  }

// the point b, as seen from the frame at a: ypush(-a.y) * xpush(b.x-a.x) * ypush(b.y) * center
hyperpoint seen_from(const lattice_point& a, const lattice_point& b) {
  ld dx = b.x - a.x, h = std::sinh(dx/2), vz = std::cosh(b.y);
  return {
    std::sinh(dx) * vz,
    std::sinh(b.y - a.y) - 2*h*h * std::sinh(a.y) * vz,
    std::cosh(b.y - a.y) + 2*h*h * std::cosh(a.y) * vz
    };
  }

// The frame which makes the image at the point a the same as in the previous frame of the animation; b is a point close
// to it, used to find the direction. If the region did not change, we get the same isometry of the band everywhere.
transmatrix continuing_frame(const lattice_point& a, const lattice_point& b) {
  auto last = [] (const lattice_point& l) { return last_lattice[l.p.y / lattice_step][l.p.x / lattice_step]; };
  auto la = last(a), lb = last(b);
  // this could be another copy of the point
  auto dist = [&] (const hyperpoint& h) { return h[2] * la[2] - h[0] * la[0] - h[1] * la[1]; };
  auto best = lb;
  for(auto& P: zebra_matrices) { auto h = mul(P, lb); if(dist(h) < dist(best)) best = h; }
  auto v = seen_from(a, b);
  return mul(frame_at(la, best), spin(std::atan2(v[1], v[0])));
  }

// Find how to move the image of a part of a region so that it is similar to the previous frame. The points should be
// ordered by size; next_to contains pairs of adjacent ones. Returns the average distance.
ld gpu_choose_move(const vector<lattice_point>& points, const vector<pair<int, int>>& next_to, transmatrix& best) {
  if((badapple_flags & 1) || points.empty()) return 0;
  auto& R = *gpu_renderer;
  vector<double> data;
  for(auto& l: points) {
    auto& mem = last_lattice[l.p.y / lattice_step][l.p.x / lattice_step];
    for(ld v: {l.x, l.y, mem[0], mem[1], mem[2]}) data.push_back(v);
    }
  R.points.upload(data);

  auto eps = [&] () { return (rand() % 10000 - 4999.5) / 10000; };
  ld best_dist = HUGE_VAL;
  vector<transmatrix> attempts;
  auto evaluate = [&] {
    auto res = R.evaluate(attempts, points.size());
    for(int i=0; i<isize(res); i++) if(res[i] < best_dist) best_dist = res[i], best = attempts[i];
    attempts.clear();
    };

  // usually, one of the points should not move
  for(auto p: next_to)
    attempts.push_back(band_from_frame(continuing_frame(points[p.first], points[p.second]), points[p.first]));
  if(attempts.size()) evaluate();
  
  if(best_dist > .1 * points.size()) {
    // every point is equivalent to one in this distance from the center (its cosh is given)
    const ld range = 6.7;
    for(int i=0; i<12000; i++) {
      ld r = acosh(1 + (range - 1) * (eps() + .5));
      attempts.push_back(mul(spin(2 * M_PI * eps()), mul(xpush(r), spin(2 * M_PI * eps()))));
      }
    evaluate();
    }

  // improve it, by moving the image around the point where it is the largest
  const int groups = 8;
  for(int g=0; g<groups; g++) {
    ld size = .5 * exp(-g * 5. / groups);
    auto F = frame_from_band(best, points[0]);
    for(int i=0; i<60; i++) {
      auto T = spin(M_PI/2 * eps() * size);
      if(i & 1) T = mul(T, mul(xpush(eps() * size), ypush(eps() * size)));
      attempts.push_back(band_from_frame(mul(F, T), points[0]));
      }
    evaluate();
    }
  return best_dist / points.size();
  }

// One part moves the frame at the center of a passage to F, and the other part to G. Move G by a symmetry of the images,
// so that they are as similar as possible. 'along' is the direction of the passage.
transmatrix match_frames(const transmatrix& F, const transmatrix& G, ld along) {
  vector<hyperpoint> tests;
  for(int d=0; d<4; d++) {
    ld a = along + d * M_PI / 2, r = d % 2 ? .75 : 1;
    tests.push_back({std::sinh(r) * std::cos(a), std::sinh(r) * std::sin(a), std::cosh(r)});
    }
  // cosh of the distance
  auto dist = [] (const hyperpoint& a, const hyperpoint& b) { return a[2] * b[2] - a[0] * b[0] - a[1] * b[1]; };
  hyperpoint center{F[2], F[5], F[8]};
  ld best_value = HUGE_VAL;
  transmatrix best = G;
  for(auto& S: symmetries) {
    auto T = mul(S, G);
    // move it as close as possible
    for(bool again = true; again; ) {
      again = false;
      ld d = dist(center, hyperpoint{T[2], T[5], T[8]}) - 1e-9;
      for(auto& P: zebra_matrices) {
        auto h = mul(P, hyperpoint{T[2], T[5], T[8]});
        if(dist(center, h) < d) { T = mul(P, T); fixmatrix(T); again = true; break; }
        }
      }
    ld value = 0;
    for(auto& h: tests) value = max(value, dist(mul(F, h), mul(T, h)));
    if(value < best_value) best_value = value, best = T;
    }
  return best;
  }

// how many times the regions of a frame can be cut again, because they were too deep; after this many times, just
// leave the points which are too deep without tiles
const int max_cutting_rounds = 6;

// Find X and Y for all the regions of the current frame, after cutting the ones which are too deep.
void gpu_map_regions(region_finder& finder) {
  auto& R = *gpu_renderer;
  for(int round=0; finder.regions.size(); round++) {
    gpu_prepare_regions(finder);
    stage_done("building grids");
    R.solve_y();
    stage_done("solving");
    
    vector<found_region> good;
    for(int i=0; i<isize(gpu_regions); i++) {
      auto& r = R.regions[i];
      auto& f = finder.regions[i];
      if(r.depth > gpu::max_depth && f.can_cut && round < max_cutting_rounds) {
        printf("region of %d points has depth %Lf, needs to be cut\n", r.qty, r.depth);
        vector<ipoint> points;
        for(auto& t: r.too_deep) points.push_back(finder.pixel_at(t.second));
        finder.cut_branches(f, points, gpu_regions[i].ends[0], gpu_regions[i].ends[1]);
        }
      else good.push_back(std::move(f));
      }
    bool failed = good.size() < finder.regions.size();
    finder.regions = std::move(good);
    if(!failed) break;
    finder.find_regions();
    show_log(finder);
    stage_done("finding regions");
    }
  if(finder.regions.empty()) return;
  
  R.solve_x();
  if(gpu_part_of.size()) R.part_of.upload(gpu_part_of);
  else R.part_of.need(R.solver.N * sizeof(int)), gpu::run("clear_ints", R.solver.N, R.part_of);
  stage_done("solving");
  }

// The coordinates are needed by the CPU only for some of the points. For every region, there are:
// * some points everywhere, to find the center
// * the points of the lattice, and then the points to the right and below for each of them
struct sampled_points {
  vector<int> ids;            // the numbers of the unknowns
  vector<ipoint> places;      // the pixels, only for the lattice
  vector<double> xs, ys;      // X and Y, 2 numbers for each point; see renderer::get
  
  void get(const region_finder& finder) {
    auto& R = *gpu_renderer;
    for(int i=0; i<isize(gpu_regions); i++) {
      auto& r = R.regions[i];
      auto& g = gpu_regions[i];
      auto& f = finder.regions[i];
      g.first_sample = size(ids);
      for(int j=0; j<1001; j++) ids.push_back(r.first + (2*j+1) * (long long) r.qty / 2002);
      g.samples = size(ids) - g.first_sample;
      g.first_lattice = size(ids);
      g.first_place = size(places);
      for(int j=f.first_run; j<f.first_run+f.runs; j++) {
        auto& run = finder.region_runs[j];
        if(run.y % lattice_step) continue;
        for(int x=(run.x0 + lattice_step - 1) / lattice_step * lattice_step; x<run.x1; x+=lattice_step)
          ids.push_back(run.id + x - run.x0), places.emplace_back(x, run.y);
        }
      g.lattice = size(ids) - g.first_lattice;
      for(int j=0; j<g.lattice; j++) for(int d: {0, 3}) {
        int k = ids[g.first_lattice + j], k2 = finder.find_pixel(f, places[g.first_place + j] + dv[d]);
        ids.push_back(k2 >= 0 ? k2 : k);
        }
      }
    xs = R.get(0, ids); ys = R.get(1, ids);
    }
  };

// aligning and drawing a single region, which is already mapped
struct region_drawer {
  const region_finder& finder;
  const sampled_points& samples;
  gpu::renderer& R;
  // three descriptions of this region
  const found_region& f;
  gpu::renderer::region& r;
  const gpu_region& g;
  
  region_drawer(const region_finder& finder, const sampled_points& samples, int i) : finder(finder), samples(samples),
    R(*gpu_renderer), f(finder.regions[i]), r(R.regions[i]), g(gpu_regions[i]) {}
  
  // the band coordinates change by this when X changes by 1
  ld xscale;
  
  // the points of the lattice, their numbers, and the parts they are in
  vector<lattice_point> lattice;
  std::map<ipoint, int> index_of;
  vector<int> lattice_ids, lattice_part;
  
  // a soft cut which separates two different parts: its ends, the points on both sides of its center, and their parts
  struct passage { int k, k2, parts[2]; ipoint a, b; };
  vector<passage> passages;
  
  // how the parts are moved; see renderer::set_moves
  vector<transmatrix> moves;
  vector<int> origins;
  
  int part_of(int id) { return gpu_part_of.empty() ? 0 : gpu_part_of[id]; }
  
  void find_center() {
    vector<double> centers;
    for(int j=g.first_sample; j<g.first_sample+g.samples; j++) centers.push_back(samples.xs[2*j]);
    std::nth_element(centers.begin(), centers.begin() + g.samples/2, centers.end());
    r.xcenter = centers[g.samples/2];
    }
  
  void find_lattice() {
    auto &ids = samples.ids;
    auto &xs = samples.xs, &ys = samples.ys;
    for(int j=0; j<g.lattice; j++) {
      // n and n+1 are the points to the right and below
      int k = g.first_lattice + j, n = g.first_lattice + g.lattice + 2*j;
      lattice_point l;
      l.p = samples.places[g.first_place + j];
      l.x = ((xs[2*k] - r.xcenter) + xs[2*k+1]) * xscale;
      l.y = R.band_y(ys[2*k], ys[2*k+1]);
      // the map is conformal, so the derivatives of X are enough
      ld d1 = (xs[2*n] - xs[2*k]) + (xs[2*n+1] - xs[2*k+1]), d2 = (xs[2*n+2] - xs[2*k]) + (xs[2*n+3] - xs[2*k+1]);
      l.size = 1 / (std::hypot(d1, d2) * xscale * std::cosh(l.y));
      // not known if there is nothing to the right or below
      if(ids[n] == ids[k] || ids[n+1] == ids[k]) l.size = 0;
      // too deep to be known, and not visible; the coordinates could be even infinite, so they must not be used
      if(!(abs(l.y) < gpu::max_depth + 5) || !(l.size > 0)) l.size = l.y = 0;
      index_of[l.p] = size(lattice);
      lattice.push_back(l);
      lattice_ids.push_back(ids[k]);
      lattice_part.push_back(part_of(ids[k]));
      }
    }
  
  void find_passages() {
    for(auto& c: g.cuts) {
      passage p;
      p.k = finder.find_pixel(f, middle(c));
      p.k2 = p.k < 0 ? -1 : finder.find_pixel(f, middle(c) + dv[c.a.x == c.b.x ? 0 : 3]);
      if(p.k2 < 0) continue;
      p.parts[0] = part_of(p.k); p.parts[1] = part_of(p.k2);
      p.a = c.a; p.b = c.b;
      if(p.parts[0] != p.parts[1]) passages.push_back(p);
      }
    }
  
  // Align a part to the previous frame. 'from' is another part, already aligned, on the other side of some passage, or -1.
  void align_part(int part, int from) {
    // The previous image is the most important where it is the largest, since any changes are the most visible there.
    vector<pair<ld, int>> order;
    int step = lattice_step * coarse_lattice;
    for(;; step /= 2) {
      for(int j=0; j<g.lattice; j++) {
        auto& l = lattice[j];
        if(lattice_part[j] == part && l.size > 0 && l.p.x % step == 0 && l.p.y % step == 0) order.emplace_back(-l.size, j);
        }
      if(order.size() >= 40 || step == lattice_step) break;
      order.clear();
      }
    sort(order.begin(), order.end());
    order.resize((order.size() + 2) / 3);
    // moves[part] describes what happens to the point of the axis which is the closest to the largest point
    if(order.size()) origins[part] = int(floor(lattice[order[0].second].x + .5));
    vector<lattice_point> points;
    vector<int> position(g.lattice, -1);
    for(auto o: order) {
      position[o.second] = size(points);
      points.push_back(lattice[o.second]);
      points.back().x -= origins[part];
      }
    vector<pair<int, int>> next_to;
    for(int i=0; i<isize(points); i++) for(auto dir: {ipoint(1, 0), ipoint(0, 1), ipoint(-1, 0), ipoint(0, -1)}) {
      auto it = index_of.find(points[i].p + ipoint(dir.x * step, dir.y * step));
      if(it != index_of.end() && position[it->second] >= 0) next_to.emplace_back(i, position[it->second]);
      }
    ld dist = gpu_choose_move(points, next_to, moves[part]);
    // nothing similar in the previous frame, so avoid bending the image
    if(dist > .3 && from >= 0) moves[part] = moves[from], origins[part] = origins[from];
    printf("average distance: %Lf, %d points\n", dist, isize(points));
    }
  
  // align all the parts, starting with the largest one, and then going through the passages
  void align() {
    moves.assign(g.parts, xpush(0));
    origins.assign(g.parts, 0);
    vector<int> part_points(g.parts, 0);
    for(int p: lattice_part) part_points[p]++;
    vector<char> known(g.parts, false);
    vector<pair<int, int>> queue;   // parts, and the ones we came from
    queue.emplace_back(std::max_element(part_points.begin(), part_points.end()) - part_points.begin(), -1);
    known[queue[0].first] = true;
    for(int q=0; q<isize(queue); q++) {
      auto [part, from] = queue[q];
      for(auto& p: passages) for(int z: {0, 1}) if(p.parts[z] == part && !known[p.parts[!z]]) {
        known[p.parts[!z]] = true;
        queue.emplace_back(p.parts[!z], part);
        }
      align_part(part, from);
      }
    }
  
  // describe the passages, as explained at 'soft cuts' in gpu_kernels.cpp
  void prepare_seams() {
    // Five points for each passage: the center, a point on the other side, and the ends, all moved by the first part, and
    // the center again, moved by the second one.
    vector<int> seam_ids, seam_parts;
    for(auto& p: passages) {
      for(int k: {p.k, p.k2, finder.find_pixel(f, p.a), finder.find_pixel(f, p.b)})
        seam_ids.push_back(k), seam_parts.push_back(p.parts[0]);
      seam_ids.push_back(p.k); seam_parts.push_back(p.parts[1]);
      }
    auto frames = R.place(r, seam_ids, seam_parts, false);
    auto xs = R.get(0, seam_ids), ys = R.get(1, seam_ids);
    
    vector<vector<double>> found(g.parts);
    for(int i=0; i<isize(passages); i++) {
      auto& p = passages[i];
      auto at = [&] (int j) {
        j += 5 * i;
        lattice_point l;
        l.x = ((xs[2*j] - xs[10*i]) + (xs[2*j+1] - xs[10*i+1])) * xscale;
        l.y = R.band_y(ys[2*j], ys[2*j+1]);
        return l;
        };
      auto c = at(0);
      // too deep to be visible
      if(!(abs(c.y) < gpu::max_depth + 5)) continue;
      auto e1 = seen_from(c, at(2)), e2 = seen_from(c, at(3)), across = seen_from(c, at(1));
      // the line through e1 and e2
      hyperpoint line;
      for(int j=0; j<3; j++) line[j] = e1[(j+1)%3] * e2[(j+2)%3] - e1[(j+2)%3] * e2[(j+1)%3];
      ld norm = sqrt(line[0] * line[0] + line[1] * line[1] - line[2] * line[2]);
      // positive in parts[0]
      if((across[0] * line[0] + across[1] * line[1] + (across[2] - 1) * line[2]) > 0) norm = -norm;
      if(!(abs(norm) > 0) || std::isinf(norm)) continue;
      for(auto& v: line) v /= norm;
      auto F = frames[5*i], G = match_frames(F, frames[5*i+4], std::atan2(line[1], line[0]));
      for(int z: {0, 1}) {
        auto& data = found[p.parts[z]];
        data.push_back(xs[10*i]); data.push_back(xs[10*i+1]); data.push_back(c.y);
        for(ld v: line) data.push_back(z ? -v : v);
        gpu::flatten(data, z ? G : F);
        gpu::flatten(data, z ? F : G);
        }
      }
    vector<int> first = {0};
    vector<double> seams;
    for(auto& data: found) {
      seams.insert(seams.end(), data.begin(), data.end());
      first.push_back(seams.size() / gpu::seam_size);
      }
    R.set_seams(first, seams);
    }
  
  // remember the locations for the next frame
  void save_lattice() {
    auto frames = R.place(r, lattice_ids, lattice_part, true);
    for(int j=0; j<g.lattice; j++) {
      auto p = lattice[j].p;
      hyperpoint h{frames[j][2], frames[j][5], frames[j][8]};
      // not known in the narrow branches which are too deep to compute
      if(!std::isfinite(h[0]) || !std::isfinite(h[1]) || !std::isfinite(h[2])) h = hyperpoint{0, 0, 1};
      next_lattice[p.y / lattice_step][p.x / lattice_step] = h;
      }
    next_cuts.insert(next_cuts.end(), g.cuts.begin(), g.cuts.end());
    }
  
  void draw() {
    if(!(r.cscale > 1e-6)) { printf("failed\n"); return; }
    xscale = acos(ld(-1)) / r.cscale;
    find_center();
    find_lattice();
    find_passages();
    stage_done("preparing alignment");
    align();
    stage_done("aligning");
    R.set_moves(r, moves, origins);
    if(passages.size()) prepare_seams();
    R.draw(r, g.s);
    save_lattice();
    stage_done("drawing");
    }
  };

// process current_frame, and put the result in the memory of the GPU
void gpu_process_frame() {
  auto& R = *gpu_renderer;
  auto& finder = current_frame->finder;
  show_log(finder);
  R.out.upload(current_frame->colors);
  
  gpu_map_regions(finder);
  if(finder.regions.size()) {
    sampled_points samples;
    samples.get(finder);
    for(int i=0; i<isize(gpu_regions); i++) {
      auto& r = R.regions[i];
      printf("region %d: side %d, %d points, scale %Lf, depth %Lf\n", i, gpu_regions[i].s, r.qty, r.cscale, r.depth);
      region_drawer(finder, samples, i).draw();
      }
    R.solver.keep_solution();
    last_regions = std::move(gpu_regions);
    }
  
  last_lattice = next_lattice;
  last_cuts = std::move(next_cuts);
  next_cuts.clear();
  }
#endif

int video_out;

string shell_quote(const string& s) {
  string res = "'";
  for(char c: s) if(c == '\'') res += "'\\''"; else res += c;
  return res + "'";
  }

// Save or load the locations in the last frame, which the next one should be aligned to. This way, the
// animation can be rendered in parts, and there is no jump between them.

template<class T> void transfer_list(vector<T>& v, FILE *f, bool save) {
  int qty = v.size();
  if((save ? fwrite(&qty, sizeof(qty), 1, f) : fread(&qty, sizeof(qty), 1, f)) != 1) die("could not transfer the state");
  v.resize(qty);
  for(auto& c: v)
    if((save ? fwrite(&c, sizeof(c), 1, f) : fread(&c, sizeof(c), 1, f)) != 1) die("could not transfer the state");
  }

template<class T> void transfer_rows(vector2<T>& v, FILE *f, bool save) {
  for(auto& row: v) {
    auto qty = save ? fwrite(row.data(), sizeof(T), row.size(), f) : fread(row.data(), sizeof(T), row.size(), f);
    if(qty != row.size()) die("could not transfer the state");
    }
  }

void transfer_state(const string& fname, bool save) {
  FILE *f = fopen(fname.c_str(), save ? "wb" : "rb");
  if(!f) die("could not open: " + fname);
  // the last one also tells the version of this format
  int header[3] = {SX, SY, use_gpu() + 4}, expected[3] = {SX, SY, use_gpu() + 4};
  if(save) fwrite(header, sizeof(header), 1, f);
  else if(fread(header, sizeof(header), 1, f) != 1 || !std::equal(header, header+3, expected))
    die("this state is for other settings, or from another version: " + fname);
  transfer_list(last_lines, f, save);
  #if CAP_GPU
  if(use_gpu()) {
    transfer_rows(last_lattice, f, save);
    transfer_list(last_cuts, f, save);
    }
  else
  #endif
    transfer_rows(last_points, f, save);
  if(fclose(f)) die("could not write: " + fname);
  }

void badapple(int fbase, int froof, const char *outfile) {
  SX = orig_sx * badapple_scale; SY = orig_sy * badapple_scale;
  opixels.resize2(SX, SY);
  
  bblack = readPng("badapple-black.png");
  bwhite = readPng("badapple-white.png");

  if(!use_gpu()) {
    last_points.resize2(SX, SY);
    next_points.resize2(SX, SY);
    resize_pt();
    bblack1 = readPng("badapple-black.png");
    }

  printf("bout initializing..\n");
  bout = emptyBitmap(SX, SY);
  printf("bout initialized\n");
  
  /* actually load */
  array<int, 2> tab;
  if(pipe(&tab[0])) {
    printf("Error: %s", strerror(errno));
    exit(1);
    }

  int pid = fork();
  if(pid >= 0) setpgid(pid, 0);
  input_process = pid;
  fflush(stdout);

  fprintf(stderr, "pipe is %d:%d\n", tab[0], tab[1]);

  if(pid == 0) {
    fprintf(stderr, "in child\n");
   fprintf(stderr, "making fformat\n");
    ::close(tab[0]);
    // skip the frames we do not need
    string skip = fbase > 0 ? " -vf trim=start_frame=" + std::to_string(fbase) + ",setpts=PTS-STARTPTS" : "";
    string command = "ffmpeg -y -i " + shell_quote(badapple_input) + skip
      + " -f rawvideo -pix_fmt bgra /dev/fd/" + std::to_string(tab[1]) + " 2>/dev/null </dev/null";
    int sys = system(command.c_str());
    fprintf(stderr, "input system call returned %d: %s\n", sys, strerror(errno));
    ::close(tab[1]);
    exit(0);
    }

  // otherwise the output process would keep it open too, and we would never see the end of the input
  ::close(tab[1]);

  array<int, 2> tab_out;
  if(pipe(&tab_out[0])) {
    printf("Error: %s", strerror(errno));
    exit(1);
    }
  
  int pid_out = fork();
  if(pid_out >= 0) setpgid(pid_out, 0);
  output_process = pid_out;
  if(pid_out == 0) {
    // the input process should be stopped when the main process closes this
    ::close(tab[0]);
    close(0);
    if(dup(tab_out[0]) != 0) exit(1);
    if(close(tab_out[1]) != 0) exit(1);
    if(close(tab_out[0]) != 0) exit(1);
    string command = "ffmpeg -y -f rawvideo -pix_fmt bgra -s " + std::to_string(SX) + "x" + std::to_string(SY)
      + " -r " + shell_quote(badapple_fps) + " -i - " + badapple_encode + " " + shell_quote(outfile) + " 2>/dev/null";
    int sys = system(command.c_str());
    fprintf(stderr, "output system call returned %d: %s\n", sys, strerror(errno));
    exit(0);
    }
  
  close(tab_out[0]);
  
  text_progress = false;

  video_out = tab_out[1];
  
  #if CAP_GPU
  // this has to be after creating the other processes, GPU drivers do not support fork
  if(use_gpu()) gpu_init();
  #endif
  
  if(badapple_load != "") transfer_state(badapple_load, false);
  
  progress.from = progress.frame = fbase; progress.to = froof;
  progress.start = progress.frame_start = progress.stage_time = std::chrono::steady_clock::now();
  progress.last_stage = "starting";
  if(!use_gpu()) stuck_limit = 0;
  std::thread reporter;
  if(progress_interval) reporter = std::thread(progress_thread);
  
  // While the GPU is busy with a frame, the CPU prepares the next one, and sends the previous one to the output.
  const bool background = use_gpu();
  prepared_frame frames[2];
  std::future<void> preparing, writing;
  // did we make more cuts since we have started preparing this frame?
  bool lines_changed = false;
  vector<color> result, written;
  double write_time = 0;
  
  for(int i=fbase; i<froof; i++) {
  
    stage_times.clear(); stage_done(nullptr);
    current_frame = &frames[i & 1];
    if(preparing.valid()) {
      preparing.get();
      if(lines_changed && !current_frame->missing) current_frame->finder.start(current_frame->colors, last_lines);
      }
    else current_frame->prepare(tab[0], last_lines);
    if(current_frame->missing) { printf("the input ends at frame %d\n", i); break; }
    
    if(i == fbase) {
      // finding the first frame could take a while
      std::lock_guard<std::mutex> g(progress.lock);
      progress.start = progress.frame_start = std::chrono::steady_clock::now();
      }
    
    // if(i < 150 || i >= 180) continue;
    // if(i != 571) continue;
    printf("\n\nprocessing frame %d\n", i);
    stage_done("waiting for the frame");
    
    title = "Bad Apple frame " + std::to_string(i);
    
    last_lines = current_frame->finder.lines;
    if(background && i+1 < froof)
      preparing = std::async(std::launch::async, &prepared_frame::prepare, &frames[!(i & 1)], tab[0], last_lines);
    
    #if CAP_GPU
    if(use_gpu()) gpu_process_frame();
    else
    #endif
      {
      process_frame();
      show_log(current_frame->finder);
      stage_done("mapping");
      }
    lines_changed = current_frame->finder.lines.size() != last_lines.size();
    last_lines = current_frame->finder.lines;
    
    result.resize(SX * (size_t) SY);
    #if CAP_GPU
    if(use_gpu()) {
      gpu_renderer->out.download(result);
      if(badapple_png) for(int y=0; y<SY; y++) std::copy_n(&result[y * (size_t) SX], SX, &opixels[y][0]);
      }
    else
    #endif
      for(int y=0; y<SY; y++) std::copy_n(&opixels[y][0], SX, &result[y * (size_t) SX]);
    if(writing.valid()) writing.get();
    std::swap(result, written);
    double last_write_time = write_time;
    if(!states_to_video) writing = std::async(std::launch::async, [&] {
      auto start = std::chrono::steady_clock::now();
      for(size_t at = 0, all = 4 * written.size(); at < all; ) {
        auto qty = write(tab_out[1], (char*) written.data() + at, all - at);
        if(qty <= 0) break;
        at += qty;
        }
      write_time = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      });
    if(!background && writing.valid()) writing.get();
    printf("written\n");
    stage_done("writing");
    printf("times:");
    for(auto& p: stage_times) printf(" %s %.3f", p.first.c_str(), p.second);
    printf("\n%s: reading %.3f finding regions %.3f writing %.3f\n", background ? "in the background" : "including",
      current_frame->reading, current_frame->finding, background ? last_write_time : write_time);

    {
      std::lock_guard<std::mutex> g(progress.lock);
      progress.frame = i + 1;
      progress.frame_start = std::chrono::steady_clock::now();
      }

    if(!badapple_png) continue;
    printf("test export\n");
    for(int y=0; y<SY; y++)
    for(int x=0; x<SX; x++)
      bout[y][x] = opixels[y][x] | 0xFF000000;
    char tformat[100]; sprintf(tformat, "testing%05d.png", i);
    writePng(tformat, bout);
    }
  
  if(preparing.valid()) preparing.get();
  if(writing.valid()) writing.get();
  
  if(badapple_save != "") transfer_state(badapple_save, true);
  
  if(progress_interval) {
    { std::lock_guard<std::mutex> g(progress.lock); progress.finished = true; }
    reporter.join();
    }
  
  video_out = 0;
  
  ::close(tab[0]);
  printf("waiting for input process to terminate\n");
  wait(nullptr);

  ::close(tab_out[1]);
  printf("waiting for output process to terminate\n");
  wait(nullptr);

  printf("all done\n");
  }

vector<int> fdivides = { 0, 444, 820, 1263, 1686, 1910, 2247, 2501, 2951, 3273, 3672, 3982, 4188, 4593, 5036, 5354, 5946, 6360, 6513, 6572 };

void badapple_segment(int seg) {
  char buf[64];
  sprintf(buf, "bad-apple-nconf2-%02d.mp4", seg);
  badapple(fdivides[seg], fdivides[seg+1], buf);
  }

void badapple_segment_info() {
  for(int seg=0; seg<18; seg++) {
    printf("expected length = %f\n", (fdivides[seg+1] - fdivides[seg]) / 30.);
    char buf[640];
    sprintf(buf, "mp4info bad-apple-nconf-%02d.mp4", seg);
    system(buf);
    }
  }

}
