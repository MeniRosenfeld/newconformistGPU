// to make the Bad Apple video
// the orig video: https://www.youtube.com/watch?v=P9EZy8ZzlVU
// making of: https://www.youtube.com/watch?v=NGixk6jVVNM

// The original version worked only with the video above. Other inputs, the GPU version, soft cuts, and the options
// other than -badapple-i, -seg, -seg-info, -scale, -flags and -states were added in 2026; see CHANGES.md and
// docs/bad-apple.md.

// to render all segments in parallel: (you need ../bad-apple.mkv of size 480x360, 6572 frames)
// for s in {0..17}
// do ./nconf -badapple-flags 4 -badapple-seg $s &
// done
// for s in {0..17}
// do wait
// done

#include <sys/wait.h>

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

// All the sizes in pixels were chosen for the height of 360, so they need to be adjusted for larger outputs.
double size_factor() { return max(1., SY / 360.); }

// width of the lines where the regions are cut; 0 = the same proportion as at the height of 360
int badapple_cut = 0;

// a region is cut if going around it is this many times longer than the cut; larger = fewer cuts
ld badapple_cut_ratio = 20;

// Jumping tiles are the most visible in large regions, and cuts are the most visible in small ones. So, the ratio above is for
// a region as large as the whole image, and it is multiplied by (size of the image / size of the region) to this power,
// where the size is the square root of the area. 0 = the same ratio for all regions
ld badapple_cut_exponent = 0;

ld cut_ratio_for(size_t area) {
  return max<ld>(badapple_cut_ratio, 0) * pow(sqrt(ld(SX) * SY / max<size_t>(area, 1)), badapple_cut_exponent);
  }

// GPU only: Regions which are not cut are still divided into parts in the same way, using this ratio. The parts are
// moved independently, and the image is bent a bit between them. 0 = do not divide
ld badapple_soft_ratio = 0;

// with a larger ratio, regions are still cut if some points have the band coordinate larger than this,
// because ld is not precise enough there
const ld max_depth = 33;

// Regions with fewer pixels are not mapped. In large videos, much smaller areas (compared to the image) are worth mapping,
// so this does not depend on the resolution.
int badapple_min_region = 100;

// Every progress_interval seconds, print what is done to stderr. This is done by a separate thread, so we can also see
// where the program is stuck, if it is. progress_end is the end of the whole video, if this is only a part of it.
int progress_interval = 0, progress_end = 0;

// with the GPU: if nothing is finished for this many seconds, exit with the code stuck_exit_code, so that the script can try again; 0 = wait forever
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
      fprintf(stderr, "stuck in frame %d: nothing done for %s after '%s'\n", p.frame, nice_time(idle).c_str(), p.last_stage.c_str());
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
    string s = string(clock) + " frame " + std::to_string(p.frame) + ", " + std::to_string(done) + " of " + std::to_string(p.to - p.from) + " done";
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
vector2<int> map_id;

auto& get_map(ipoint p) { return map_id[p]; }

vector2<color> ipixels, opixels;

vector<int> which_side;

color& ipixels_scaled(int x, int y) {
  return ipixels[(y+.5) / badapple_scale][(x+.5) / badapple_scale];
  }

// 0 (black) or 1 (white) for every pixel of the output
vector2<char> side_map;

int side(int x, int y) { return side_map[y][x]; }

// Specks (4-connected areas on the other side than what is around them) with fewer pixels than this are ignored;
// -1 = the same proportion as 4 pixels at the height of 360.
// Noise in the video creates many of them close to the edges, and every one is a hole which would need a cut.
int badapple_min_speck = -1;

void remove_specks() {
  int limit = badapple_min_speck >= 0 ? badapple_min_speck : int(4 * size_factor() * size_factor() + .5);
  if(limit < 2) return;
  static vector2<char> visited;
  visited.resize2(SX, SY);
  for(auto& row: visited) std::fill(row.begin(), row.end(), 0);
  vector<ipoint> area;
  int qty = 0, total = 0;
  for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) {
    // only the first pixels of areas can be here
    if(visited[y][x] || (x && side(x-1, y) == side(x, y)) || (y && side(x, y-1) == side(x, y))) continue;
    int s = side(x, y);
    area = { ipoint(x, y) };
    visited[y][x] = 1;
    // specks at the edge of the image are left alone, as they could be larger objects entering it
    bool small = true;
    for(int i=0; i<int(area.size()) && small; i++) for(auto d: dv) {
      auto p = area[i] + d;
      if(p.x < 0 || p.y < 0 || p.x >= SX || p.y >= SY) { small = false; break; }
      if(side(p.x, p.y) != s || visited[p.y][p.x] == 1) continue;
      // connected to an area which is known to be large
      if(visited[p.y][p.x] == 2) { small = false; break; }
      visited[p.y][p.x] = 1;
      area.push_back(p);
      if(int(area.size()) >= limit) { small = false; break; }
      }
    for(auto p: area) visited[p.y][p.x] = small ? 0 : 2;
    if(!small) continue;
    for(auto p: area) side_map[p.y][p.x] = !s;
    qty++; total += area.size();
    }
  if(qty) printf("removed %d specks, %d pixels\n", qty, total);
  }

int sideno;
int psideno;

void remove_stars(vector<ipoint>& pixels, int s) {
  for(int y=4; y<SY-4; y++)
  for(int x=4; x<SX-4; x++) {
    ipoint p{x, y};
    if(side(p.x, p.y) != s) {
      for(int a=-4; a<4; a++) {
        if(side(p.x-a, p.y-4) != s) goto next;
        if(side(p.x-4, p.y+a) != s) goto next;
        if(side(p.x+4, p.y+4) != s) goto next;
        if(side(p.x+4, p.y-a) != s) goto next;
        }
      }
    pixels.push_back(p); get_map(p) = sideno;
    next: ;
    }
  }

vector<ipoint> compute_pixels(int x, int y, int s) {
  printf("point %d,%d has side %d while recorded %d:%d, sideno = %d/%d\n", x, y, s, map_id[y][x], which_side[map_id[y][x]], sideno, psideno);

  
  vector<ipoint> pixels;

  auto add = [&] (ipoint p) {
    if(side(p.x, p.y) != s) return;
    if(p.x < 2 || p.x >= SX-2) return;
    if(p.y < 2 || p.y >= SY-2) return;
    if(get_map(p) != psideno) return;
    pixels.push_back(p);
    get_map(p) = sideno;
    };

  add(ipoint{x, y});
  
  for(int j=0; j<isize(pixels); j++) 
  for(int d=0; d<4; d++)
    add(pixels[j] + dv[d]);
  
  printf("number of points: %d starting from: %d,%d\n", int(pixels.size()), x, y);
  
  // remove_stars(pixels, s);
  
  return pixels;
  }

void extend_outside(vector<ipoint>& pixels) { return;
  vector2<char> a_outside;
  a_outside.resize2(SX, SY);
  
  for(int y=0; y<SY; y++)
  for(int x=0; x<SX; x++) a_outside[y][x] = false;
  
  vector<ipoint> apixels;
  
  auto add1 = [&] (ipoint p) {
    if(p.x < 0 || p.x >= SX) return;
    if(p.y < 0 || p.y >= SY) return;
    if(get_map(p) == sideno) return;
    if(a_outside[p]) return;
    apixels.push_back(p);
    a_outside[p] = true;
    };

  for(int y=0; y<SY; y++) add1({0, y}), add1({SX-1, y});
  for(int x=0; x<SX; x++) add1({x, 0}), add1({x, SY-1});

  for(int j=0; j<isize(apixels); j++) for(int d=0; d<4; d++) add1(apixels[j] + dv[d]);
  
  for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) if(!a_outside[y][x]) if(map_id[y][x] != sideno) {
    pixels.push_back(ipoint{x, y});
    map_id[y][x] = sideno;
    }
  
  printf("number of points now: %d (apixels = %d)\n", int(pixels.size()), int(apixels.size()));
  }

long long sqdist(ipoint a, ipoint b) {
  long long dx = a.x - b.x, dy = a.y - b.y;
  return dx*dx + dy*dy;
  }

// indices of the two boundary points which are the farthest from each other
// (the first such pair, if there are many). They must be vertices of the convex hull.

pair<int, int> farthest_pair(const vector<tuple<ipoint, int>>& ab) {
  std::map<ipoint, int> first_index;
  for(int i=0; i<isize(ab); i++) first_index.emplace(std::get<0>(ab[i]), i);
  
  vector<pair<ipoint, int>> hull;
  auto add_chain = [&] (auto from, auto to) {
    int base = size(hull);
    for(auto it = from; it != to; ++it) {
      while(isize(hull) >= base + 2) {
        auto a = hull[size(hull)-2].first, b = hull.back().first, c = it->first;
        long long turn = (long long)(b.x-a.x) * (c.y-a.y) - (long long)(b.y-a.y) * (c.x-a.x);
        if(turn > 0) break;
        hull.pop_back();
        }
      hull.push_back(*it);
      }
    };
  add_chain(first_index.begin(), first_index.end());
  add_chain(first_index.rbegin(), first_index.rend());
  
  long long best = 0;
  pair<int, int> res(0, 0);
  for(auto& h1: hull) for(auto& h2: hull) if(h1.second > h2.second) {
    auto dist = sqdist(h1.first, h2.first);
    pair<int, int> cand(h1.second, h2.second);
    if(dist > best || (dist == best && cand < res)) best = dist, res = cand;
    }
  return res;
  }

#if CAP_GPU
bool use_gpu() { return solver == solver_type::gpu; }
bool gpu_process_regions();
#endif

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

  extend_outside(pixels);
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
  
  int cnos = 0, nsno = 0;
  for(auto pix: pixels) {
    if(side(pix.x, pix.y) != s) cnos++;
    if(get_map(pix) != sideno) nsno++;
    }
  printf("errors: %d,%d\n", cnos, nsno);
  int qty = 0;
  for(auto pi: pixels) if(qty++<10) printf("%d,%d:%d,%d ", pi.x, pi.y, get_map(pi), side(pi.x, pi.y));
  printf("\n");
  
  title = t;
  return true;
  }

// Cuts similar to the ones in the previous frame are preferred, so that they do not flicker: they are considered to be better
// by this factor, so an existing cut remains even if it is a bit too bad to be created. 1 = choose the cuts in every frame
// separately
ld badapple_cut_memory = 2;

// the cuts in the previous frame, and in the current one; 'deep' ones were necessary because of the precision
struct cut_line { ipoint a, b; int s, deep, used; };
vector<cut_line> last_lines, next_lines;

// How much the cut from a to b is similar to one of the previous ones, from 0 (none) to 1 (the same). Each of them can be
// followed by one cut only, otherwise we would get more and more parallel cuts; use = true if we are making this one.
ld similar_to_last(ipoint a, ipoint b, int s, bool only_deep = false, bool use = false) {
  ld best = 0;
  cut_line *which = nullptr;
  if(badapple_cut_memory <= 1) return best;
  // the ends can move by this in one frame
  const ld move = 8 * size_factor();
  auto dist = [] (ipoint p, ipoint q) { return sqrt(ld(sqdist(p, q))); };
  for(auto& l: last_lines) if(l.s == s && !l.used && (l.deep || !only_deep)) {
    ld limit = move + dist(l.a, l.b) / 4;
    if(abs(l.a.x + l.b.x - a.x - b.x) > 2 * limit) continue;
    ld d = min(max(dist(a, l.a), dist(b, l.b)), max(dist(a, l.b), dist(b, l.a)));
    if(1 - d / limit > best) best = 1 - d / limit, which = &l;
    }
  if(use && which) which->used = true;
  return best;
  }

ld memory_factor(ld similarity) { return 1 + (badapple_cut_memory - 1) * similarity; }

void remove_line(ipoint a, ipoint b, int s, bool deep = false) {
  printf("removing line from %d,%d to %d,%d\n", a.x, a.y, b.x, b.y);
  similar_to_last(a, b, s, false, true);
  next_lines.push_back({a, b, s, deep, false});
  which_side[sideno] = !s;
  int csideno = which_side.size();
  which_side.push_back(s);
  int width = badapple_cut ? badapple_cut : int(3 * size_factor() + .5);
  int lo = -(width-1)/2, hi = width/2;
  int steps = max(1000, max(abs(b.x - a.x), abs(b.y - a.y)));
  for(int it=0; it<=steps; it++) for(int ay=lo; ay<=hi; ay++) for(int ax=lo; ax<=hi; ax++) {
    int y = a.y + (long long)(b.y - a.y) * it / steps + ay;
    int x = a.x + (long long)(b.x - a.x) * it / steps + ax;
    if(x < 0 || y < 0 || x >= SX || y >= SY) continue;
    if(map_id[y][x] == sideno)
      map_id[y][x] = csideno;
    }
  }

// Cut all the holes in the given region at once. The first component of its boundary is given by 'outer', and outer_index
// has to be set for it (and then we use it to mark the other ones, adding their points to to_clear). Every hole is connected
// to the outside, or to another hole, by the shortest lines possible (roughly: this is a minimum spanning tree).
void remove_holes(const vector<ipoint>& origpixels, const vector<pair<ipoint, int>>& outer, vector2<array<int, 4>>& outer_index, vector<ipoint>& to_clear, int s) {
  struct source { ipoint p; int component; };
  vector<source> sources;
  // the closest source for every pixel
  static vector2<int> closest;
  if(closest.empty()) closest.resize2(SX, SY);
  for(auto p: origpixels) closest[p] = -1;
  
  struct connection { ld dist; int a, b; };
  std::map<pair<int, int>, connection> connections;
  auto connect = [&] (int a, int b) {
    int ca = sources[a].component, cb = sources[b].component;
    if(ca == cb) return;
    if(ca > cb) std::swap(ca, cb), std::swap(a, b);
    connection c{ld(sqdist(sources[a].p, sources[b].p)), a, b};
    auto it = connections.find({ca, cb});
    // do not check the ones which cannot be the best anyway
    if(it != connections.end() && c.dist >= it->second.dist * badapple_cut_memory * badapple_cut_memory) return;
    ld factor = memory_factor(similar_to_last(sources[a].p, sources[b].p, s));
    c.dist /= factor * factor;
    if(it == connections.end()) connections.emplace(make_pair(ca, cb), c);
    else if(c.dist < it->second.dist) it->second = c;
    };

  vector<ipoint> queue;
  auto add = [&] (ipoint p, int component) {
    int id = sources.size();
    int& c = closest[p];
    if(c >= 0 && sources[c].component == component) return;
    sources.push_back({p, component});
    if(c >= 0) connect(c, id);
    else c = id, queue.push_back(p);
    };
  
  for(auto& o: outer) add(o.first, 0);
  int components = 1;
  for(auto p: origpixels) for(int d0=0; d0<4; d0++) if(get_map(p + dv[d0]) != sideno && outer_index[p][d0] == -1) {
    // go around the hole, in the same way as for the outer boundary
    auto xy = p; int d = d0;
    do {
      outer_index[xy][d] = -2;
      to_clear.push_back(xy);
      add(xy, components);
      auto xy1 = xy + dv[d];
      if(get_map(xy1) == sideno) xy = xy1, d = (d+3) & 3;
      else d = (d+1) & 3;
      while(get_map(xy + dv[d]) == sideno) xy = xy + dv[d], d = (d+3) & 3;
      }
    while(!(xy == p && d == d0));
    components++;
    }
  
  for(int i=0; i<isize(queue); i++) {
    auto p = queue[i];
    int c = closest[p];
    for(auto dir: dv) {
      auto p1 = p + dir;
      if(get_map(p1) != sideno) continue;
      int& c1 = closest[p1];
      if(c1 < 0) c1 = c, queue.push_back(p1);
      else if(c1 != c) connect(c, c1);
      }
    }
  
  vector<connection> order;
  for(auto& c: connections) order.push_back(c.second);
  sort(order.begin(), order.end(), [] (const connection& a, const connection& b) { return a.dist < b.dist; });
  vector<int> up(components);
  for(int i=0; i<components; i++) up[i] = i;
  auto root = [&] (int i) { while(up[i] != i) i = up[i] = up[up[i]]; return i; };
  for(auto& c: order) {
    int a = root(sources[c.a].component), b = root(sources[c.b].component);
    if(a == b) continue;
    up[a] = b;
    remove_line(sources[c.b].p, sources[c.a].p, s);
    }
  printf("removed %d holes\n", components - 1);
  }

#if CAP_GPU
// the ends of a cut; the parts are separated by the bottom or right edges of its pixels
struct soft_cut { ipoint a, b; int s; };

// the soft cuts used in the previous frame, and in this one
vector<soft_cut> last_cuts, next_cuts;

ipoint middle(const soft_cut& c) { return ipoint((c.a.x + c.b.x) / 2, (c.a.y + c.b.y) / 2); }
int length(const soft_cut& c) { return abs(c.a.x - c.b.x) + abs(c.a.y - c.b.y) + 1; }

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

// what we need to know about a region to cut it later
struct region_shape {
  bool can_cut;
  ipoint cl1, cl2;       // the best cut
  vector<pair<ipoint, int>> outer;
  vector<array<int, 3>> facing;
  vector<soft_cut> cuts;
  };

void gpu_add_region(const vector<ipoint>& pixels, int s, region_shape&& shape);
#endif

// how many times we had to cut the regions of this frame again, because they were too deep; after this many times, just
// leave the points which are too deep without tiles
int cutting_rounds;
const int max_cutting_rounds = 6;

void split_and_process(const vector<ipoint>& origpixels, int s) {

  // the rectangle containing all the pixels
  ipoint lo = origpixels[0], hi = lo;
  for(auto p: origpixels) {
    lo.x = min(lo.x, p.x); lo.y = min(lo.y, p.y);
    hi.x = max(hi.x, p.x); hi.y = max(hi.y, p.y);
    }

  tuple<ipoint, int> start_bound;
  for(int y=lo.y; y<=hi.y; y++) for(int x=lo.x; x<=hi.x; x++) {
    ipoint xy(x, y);
    for(int d=0; d<4; d++)
      if(get_map(xy) == sideno && get_map(xy + dv[d]) != sideno) {
        start_bound = {xy, d};
        goto next;
        }
    }
  
  next:
  vector<pair<ipoint, int>> outer;
  
  auto [sbxy, sd] = start_bound;
  auto [bxy, d] = start_bound;

  for(int iter=0; iter<100000000; iter++) {
    d &= 3;
    outer.emplace_back(bxy, d);
    auto cxy = bxy + dv[d];
    if(get_map(cxy) == sideno) { bxy = cxy; d--; }
    else d++;
    if(bxy == sbxy && d == sd) break;
    }
  
  printf("found boundary after %d iterations\n", int(outer.size()));
  
  // the index in outer for every point and direction, or -1
  static vector2<array<int, 4>> outer_index;
  static vector<ipoint> to_clear;
  const array<int, 4> nothing = {-1, -1, -1, -1};
  if(outer_index.empty()) {
    outer_index.resize2(SX, SY);
    for(auto& row: outer_index) std::fill(row.begin(), row.end(), nothing);
    }
  for(auto p: to_clear) outer_index[p] = nothing;
  to_clear.clear();
  for(auto& o: outer) to_clear.push_back(o.first);
  int outer_count = 0;
  for(int i=0; i<int(outer.size()); i++) {
    auto& oi = outer_index[outer[i].first];
    if(oi == nothing) outer_count++;
    if(oi[outer[i].second] == -1) oi[outer[i].second] = i;
    }
  auto in_outer = [&] (ipoint xy) { return outer_index[xy] != nothing; };
  
  vector<ipoint> inner;

  for(int y=lo.y; y<=hi.y; y++) for(int x=lo.x; x<=hi.x; x++) {
    ipoint xy(x, y);
    if(get_map(xy) == sideno) for(int d=0; d<4; d++)
      if(get_map(xy + dv[d]) != sideno && !in_outer(xy)) {
        inner.push_back(xy);
        }
    }

  printf("outer = %d, inner = %d\n", outer_count, int(inner.size()));
  
  if(inner.size()) {
    remove_holes(origpixels, outer, outer_index, to_clear, s);
    return;
    }
  
  // find the best cut
  ld bestval = HUGE_VAL;
  ipoint cl1, cl2;
  // the best cut again, but preferring the previous ones; it is made if the value is less than 1
  ld preferred = HUGE_VAL;
  ipoint pcl1, pcl2;
  bool pdeep = false;
  const ld ratio = cut_ratio_for(origpixels.size());

  // pairs of indices such that we get from one to the other one by going straight, and the distances
  vector<array<int, 3>> facing;

  {
    int os = outer.size();
    int ii=0, ij=0;

    for(int i=0; i<os; i++) {
      auto [xy, d] = outer[i];
      auto oxy = xy;
      if(d >= 2) continue;
      d ^= 2;
      int dist = 0;
      while(outer_index[xy][d] == -1) xy += dv[d], dist++;
      int j = outer_index[xy][d];
      
      #if CAP_GPU
      if(use_gpu()) facing.push_back({i, j, dist});
      #endif
      
      int idist = abs(i - j);
      
      if(idist > os/2) idist = os - idist;

      if(!idist) continue;
      ld val = ld(dist+1) / idist;
      
      // most cuts are too bad to matter, whatever was in the previous frame
      if(val * min<ld>(ratio, 20) < badapple_cut_memory) {
        ld pval = val * ratio / memory_factor(similar_to_last(oxy, xy, s));
        bool deep = false;
        // a branch which was too deep is still cut off, even if it is now a bit less deep
        if(pval >= 1 && val < .05) {
          ld similarity = similar_to_last(oxy, xy, s, true);
          if(similarity > 0) deep = true, pval = val * 20 / memory_factor(similarity);
          }
        if(pval < preferred) preferred = pval, pcl1 = oxy, pcl2 = xy, pdeep = deep;
        }
      
      if(val >= bestval) continue;

      bestval = val, cl1 = oxy, cl2 = xy, ii = i, ij = j;
      }
    printf("indices = %d,%d, cut ratio = %.1f\n", ii, ij, double(ratio));
    }

  if(!(preferred < 1)) {
    bool can_cut = bestval * 20 < 1;
    #if CAP_GPU
    if(use_gpu()) {
      auto cuts = find_soft_cuts(outer, facing, s);
      gpu_add_region(origpixels, s, { can_cut, cl1, cl2, std::move(outer), std::move(facing), std::move(cuts) });
      return;
      }
    #endif
    if(process_after_split(origpixels, s, can_cut)) return;
    printf("too deep, needs to be cut\n");
    remove_line(cl1, cl2, s, true);
    return;
    }
  
  remove_line(pcl1, pcl2, s, pdeep);
  }

void process_frame() {
  next_region = 0;
  for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) map_id[y][x] = 0; 
  
  side_map.resize2(SX, SY);
  for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) {
    auto col = ipixels_scaled(x, y);
    opixels[y][x] = col;
    side_map[y][x] = part(col, 1) < 128 ? 0 : 1;
    }
  remove_specks();
  
  which_side = {2};
  cutting_rounds = 0;
  last_lines = std::move(next_lines);
  next_lines.clear();
  
  sideno = 0;
  
  #if CAP_GPU
  find_regions:
  #endif

  for(int y=2; y<SY-2; y++)
  for(int x=2; x<SX-2; x++)
    if(side(x, y) != which_side[map_id[y][x]]) {
      // -cbi
      sideno = which_side.size();
      
      psideno = map_id[y][x];
      
      int s = side(x, y);
      which_side.push_back(s);

      auto pixels = compute_pixels(x, y, s);

      for(auto pi: pixels) map_id[pi.y][pi.x] = sideno;
      
      if(pixels.size() < size_t(max(badapple_min_region, 1))) {
        for(auto pi: pixels) {
          opixels[pi] = ipixels_scaled(pi.x, pi.y);
          }
        continue;
        }
      
      split_and_process(pixels, s);
      }

  #if CAP_GPU
  if(use_gpu()) {
    // some of them could need more cuts
    if(gpu_process_regions()) goto find_regions;
    return;
    }
  #endif

  last_points = next_points;
  }

#if CAP_GPU
// --- the GPU version: all the regions of a frame are mapped together ---

struct type_only { ptype type = ptype::outside; };
ld known_y(const type_only&) { return .5; }

struct gpu_region : region_shape {
  int s, sideno;
  pair<ipoint, int> ends[2];  // the ends of the band, as elements of outer
  int first_sample, samples, first_lattice, lattice;
  bool failed;
  int parts;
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
stencil_system gpu_system;
vector<gpu_region> gpu_regions;
vector<int> gpu_part_of;  // which part of its region every point belongs to
vector2<type_only> gpu_types;
vector2<int> gpu_ids;

// we need the previous locations only for the pixels with both coordinates divisible by this
int lattice_step;
// large regions do not need all of them to align the image, only every coarse_lattice-th one in each direction
const int coarse_lattice = 4;
vector2<hyperpoint> last_lattice, next_lattice;

void gpu_init() {
  gpu_renderer = new gpu::renderer;
  gpu_renderer->set_periods(zebra_matrices);
  gpu_renderer->set_image(0, bblack);
  gpu_renderer->set_image(1, bwhite);
  gpu_types.resize2(SX, SY);
  gpu_ids.resize2(SX, SY);
  lattice_step = max(1, int(8 * size_factor() / coarse_lattice + .5));
  last_lattice.resize2(SX / lattice_step + 1, SY / lattice_step + 1);
  for(auto& row: last_lattice) for(auto& p: row) p = {0, 0, 1};
  next_lattice = last_lattice;
  if(badapple_soft_ratio) find_symmetries();
  }

// find the parts of the last region
void find_parts(gpu_region& r, int first) {
  auto& S = gpu_system;
  int N = size(S.points);
  gpu_part_of.resize(first);
  gpu_part_of.resize(N, 0);
  r.parts = 1;
  if(r.cuts.empty()) return;

  // directions in which we cannot go: 1 = right, 2 = down
  vector<char> blocked(N - first, 0);
  for(auto& c: r.cuts) {
    ipoint lo(min(c.a.x, c.b.x), min(c.a.y, c.b.y)), hi(max(c.a.x, c.b.x), max(c.a.y, c.b.y));
    // the direction of the cut is not known if it consists of one pixel, but then it is not needed
    for(int y=lo.y; y<=hi.y; y++) for(int x=lo.x; x<=hi.x; x++) blocked[gpu_ids[y][x] - first] |= lo.x == hi.x ? 1 : 2;
    }
  vector<int> up(N - first);
  for(int i=0; i<N-first; i++) up[i] = i;
  auto root = [] (vector<int>& up, int i) { while(up[i] != i) i = up[i] = up[up[i]]; return i; };
  for(int i=0; i<N-first; i++) for(int d: {0, 3}) {
    int k = S.nei[first+i][d];
    if(k < 0 || (blocked[i] & (d ? 2 : 1))) continue;
    int a = root(up, i), b = root(up, k - first);
    if(a != b) up[max(a, b)] = min(a, b);
    }
  int parts = 0;
  vector<int> lattice_points;
  for(int i=0; i<N-first; i++) {
    int& p = gpu_part_of[first+i];
    // the roots are the first points
    if(up[i] == i) p = parts++, lattice_points.push_back(0);
    else p = gpu_part_of[first + up[i]];
    auto xy = S.points[first+i];
    const int step = lattice_step * coarse_lattice;
    if(xy.x % step == 0 && xy.y % step == 0) lattice_points[p]++;
    }

  // parts containing almost no lattice points cannot be aligned, so remove cuts, and join the parts
  vector<int> joined(parts);
  for(int i=0; i<parts; i++) joined[i] = i;
  while(r.cuts.size()) {
    int worst = -1, worst_points = 6, wa = 0, wb = 0;
    for(int i=0; i<int(r.cuts.size()); i++) {
      int k = gpu_ids[middle(r.cuts[i])], k2 = S.nei[k][r.cuts[i].a.x == r.cuts[i].b.x ? 0 : 3];
      int a = root(joined, gpu_part_of[k]), b = k2 < 0 ? a : root(joined, gpu_part_of[k2]);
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
  if(r.parts < parts) for(int k=first; k<N; k++) gpu_part_of[k] = number[gpu_part_of[k]];
  }

void gpu_add_region(const vector<ipoint>& pixels, int s, region_shape&& shape) {
  if(gpu_regions.empty()) gpu_system.clear();
  ipoint lo = pixels[0], hi = pixels[0];
  for(auto p: pixels) {
    gpu_types[p].type = ptype::inside;
    lo.x = min(lo.x, p.x); lo.y = min(lo.y, p.y);
    hi.x = max(hi.x, p.x); hi.y = max(hi.y, p.y);
    }
  ipoint lo1 = lo - ipoint(1, 1), hi1 = hi + ipoint(1, 1);
  auto ab = all_boundary(gpu_types, lo1, hi1);
  auto [end1, end2] = farthest_pair(ab);
  auto [axy, ad] = ab[end1];
  auto [bxy, bd] = ab[end2];
  split_boundary(gpu_types, axy, bxy, bd^2);

  gpu::renderer::region reg;
  reg.first = size(gpu_system.points);
  add_to_system(gpu_types, gpu_ids, gpu_system, lo, hi);
  reg.qty = size(gpu_system.points) - reg.first;
  gpu_renderer->regions.push_back(reg);
  
  gpu_region r;
  (region_shape&) r = std::move(shape);
  r.s = s; r.sideno = sideno;
  r.ends[0] = {axy + dv[ad], ad^2}; r.ends[1] = {bxy + dv[bd], bd^2};
  find_parts(r, reg.first);
  gpu_regions.push_back(std::move(r));

  for(int y=lo1.y; y<=hi1.y; y++) for(int x=lo1.x; x<=hi1.x; x++) gpu_types[y][x].type = ptype::outside;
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
  return { std::sinh(dx) * vz, std::sinh(b.y - a.y) - 2*h*h * std::sinh(a.y) * vz, std::cosh(b.y - a.y) + 2*h*h * std::cosh(a.y) * vz };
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
  for(auto p: next_to) attempts.push_back(band_from_frame(continuing_frame(points[p.first], points[p.second]), points[p.first]));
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

// Some points of this region are too deep, so cut off the branches containing them.
void cut_deep_branches(const gpu_region& g, const vector<pair<ld, int>>& too_deep) {
  int os = g.outer.size();
  std::map<pair<ipoint, int>, int> index_of;
  for(int i=0; i<os; i++) index_of.emplace(g.outer[i], i);
  auto find = [&] (ipoint p, int d) { auto it = index_of.find({p, d}); return it == index_of.end() ? -1 : it->second; };
  int e0 = find(g.ends[0].first, g.ends[0].second), e1 = find(g.ends[1].first, g.ends[1].second);
  
  int cuts = 0;
  vector<char> removed(os, false);
  if(e0 >= 0 && e1 >= 0) for(auto& t: too_deep) {
    // the closest place in the boundary
    int at = -1, best_dist = 0;
    for(int d=0; d<4; d++) {
      int dist = 0;
      auto p = gpu_system.points[t.second];
      while(get_map(p + dv[d]) == g.sideno) p = p + dv[d], dist++;
      int i = find(p, d);
      if(i >= 0 && (at < 0 || dist < best_dist)) at = i, best_dist = dist;
      }
    if(at < 0 || removed[at]) continue;
    // the best cut which has this place on one side, and the ends of the band on the other side
    ld bestval = .05;
    int from = -1, to = -1;
    for(auto& f: g.facing) {
      int i = min(f[0], f[1]), j = max(f[0], f[1]);
      auto inside = [&] (int k) { return k >= i && k < j; };
      if(inside(e0) != inside(e1) || inside(at) == inside(e0)) continue;
      ld val = ld(f[2] + 1) / (inside(at) ? j - i : os - (j - i));
      if(val >= bestval * badapple_cut_memory) continue;
      val /= memory_factor(similar_to_last(g.outer[f[0]].first, g.outer[f[1]].first, g.s));
      if(val < bestval) bestval = val, from = f[0], to = f[1];
      }
    if(from < 0) continue;
    remove_line(g.outer[from].first, g.outer[to].first, g.s, true);
    cuts++;
    int i = min(from, to), j = max(from, to);
    bool side = at >= i && at < j;
    for(int k=0; k<os; k++) if((k >= i && k < j) == side) removed[k] = true;
    }
  if(!cuts) remove_line(g.cl1, g.cl2, g.s, true);
  }

// remove these regions from the system
void gpu_remove_failed() {
  auto& regs = gpu_renderer->regions;
  auto& S = gpu_system;
  int at = 0, qty = 0;
  for(int i=0; i<isize(regs); i++) if(!gpu_regions[i].failed) {
    auto r = regs[i];
    int shift = r.first - at;
    if(shift) for(int k=at; k<at+r.qty; k++) {
      S.points[k] = S.points[k+shift];
      gpu_part_of[k] = gpu_part_of[k+shift];
      S.nei[k] = S.nei[k+shift];
      for(auto& n: S.nei[k]) if(n >= 0) n -= shift;
      for(int t: {0, 1}) S.diag[t][k] = S.diag[t][k+shift], S.rhs[t][k] = S.rhs[t][k+shift];
      }
    r.first = at; at += r.qty;
    regs[qty] = r; if(qty != i) gpu_regions[qty] = std::move(gpu_regions[i]);
    qty++;
    }
  regs.resize(qty); gpu_regions.resize(qty);
  S.points.resize(at); S.nei.resize(at); gpu_part_of.resize(at);
  for(int t: {0, 1}) S.diag[t].resize(at), S.rhs[t].resize(at);
  }

// the index of the given point, among the ones first..first+qty-1; the points of a region are ordered
int gpu_ids_at(int first, int qty, ipoint p) {
  auto b = gpu_system.points.begin() + first, e = b + qty;
  auto it = std::lower_bound(b, e, p, [] (ipoint a, ipoint b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
  return it != e && *it == p ? it - gpu_system.points.begin() : -1;
  }

// returns true if more cuts are needed
bool gpu_process_regions() {
  auto& R = *gpu_renderer;
  static bool first_batch = true;
  stage_done("finding regions");
  
  if(first_batch) {
    vector<color> pixels;
    for(auto& row: opixels) pixels.insert(pixels.end(), row.begin(), row.end());
    R.out.upload(pixels);
    first_batch = false;
    }
  
  bool more_cuts = false;
  if(gpu_regions.size()) {
    R.prepare(gpu_system);
    stage_done("building grids");
    R.solve_y();
    stage_done("solving");
    
    for(int i=0; i<isize(gpu_regions); i++) {
      auto& r = R.regions[i];
      auto& g = gpu_regions[i];
      g.failed = false;
      if(r.depth > gpu::max_depth && g.can_cut && cutting_rounds < max_cutting_rounds) {
        printf("region of %d points has depth %Lf, needs to be cut\n", r.qty, r.depth);
        sideno = g.sideno;
        cut_deep_branches(g, r.too_deep);
        g.failed = more_cuts = true;
        }
      }
    if(more_cuts) {
      cutting_rounds++;
      gpu_remove_failed();
      return true;
      }

    R.solve_x();
    R.part_of.upload(gpu_part_of);
    stage_done("solving");
    
    // get the coordinates of the pixels in the lattice, and of a number of others to find the center
    vector<int> ids;
    for(int i=0; i<isize(gpu_regions); i++) {
      auto& r = R.regions[i];
      auto& g = gpu_regions[i];
      g.first_sample = size(ids);
      for(int j=0; j<1001; j++) ids.push_back(r.first + (2*j+1) * (long long) r.qty / 2002);
      g.samples = size(ids) - g.first_sample;
      g.first_lattice = size(ids);
      for(int k=r.first; k<r.first+r.qty; k++) {
        auto p = gpu_system.points[k];
        if(p.x % lattice_step == 0 && p.y % lattice_step == 0) ids.push_back(k);
        }
      g.lattice = size(ids) - g.first_lattice;
      // also the points to the right and below
      for(int j=0; j<g.lattice; j++) for(int d: {0, 3}) {
        int k = ids[g.first_lattice + j], k2 = gpu_system.nei[k][d];
        ids.push_back(k2 >= 0 ? k2 : k);
        }
      }
    auto xs = R.get(0, ids), ys = R.get(1, ids);

    for(int i=0; i<isize(gpu_regions); i++) {
      auto& r = R.regions[i];
      auto& g = gpu_regions[i];
      printf("region %d: side %d, %d points, scale %Lf, depth %Lf\n", i, g.s, r.qty, r.cscale, r.depth);
      if(!(r.cscale > 1e-6)) { printf("failed\n"); continue; }
      
      vector<double> centers;
      for(int j=g.first_sample; j<g.first_sample+g.samples; j++) centers.push_back(xs[2*j]);
      std::nth_element(centers.begin(), centers.begin() + g.samples/2, centers.end());
      r.xcenter = centers[g.samples/2];
      
      // the band coordinates of the lattice
      vector<lattice_point> lattice;
      std::map<ipoint, int> index_of;
      ld xscale = acos(ld(-1)) / r.cscale;
      for(int j=0; j<g.lattice; j++) {
        int k = g.first_lattice + j, n = g.first_lattice + g.lattice + 2*j;
        lattice_point l;
        l.p = gpu_system.points[ids[k]];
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
        }
      
      stage_done("preparing alignment");
      
      // Align every part; the previous image is the most important where it is the largest, since any changes are the
      // most visible there. Start with the largest part, and then go through the passages.
      vector<int> lattice_part;
      for(auto& l: lattice) lattice_part.push_back(gpu_part_of[ids[g.first_lattice + (&l - &lattice[0])]]);
      vector<int> part_points(g.parts, 0);
      for(int p: lattice_part) part_points[p]++;
      struct passage { int k, k2, parts[2]; ipoint a, b; };
      vector<passage> passages;
      for(auto& c: g.cuts) {
        passage p;
        p.k = gpu_ids_at(r.first, r.qty, middle(c));
        p.k2 = p.k < 0 ? -1 : gpu_system.nei[p.k][c.a.x == c.b.x ? 0 : 3];
        if(p.k2 < 0) continue;
        p.parts[0] = gpu_part_of[p.k]; p.parts[1] = gpu_part_of[p.k2];
        p.a = c.a; p.b = c.b;
        if(p.parts[0] != p.parts[1]) passages.push_back(p);
        }
      vector<transmatrix> moves(g.parts, xpush(0));
      vector<int> origins(g.parts, 0);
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
        vector<pair<ld, int>> order;
        int step = lattice_step * coarse_lattice;
        for(;; step /= 2) {
          for(int j=0; j<g.lattice; j++) if(lattice_part[j] == part && lattice[j].size > 0 && lattice[j].p.x % step == 0 && lattice[j].p.y % step == 0)
            order.emplace_back(-lattice[j].size, j);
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
        bool fresh = dist > .3;
        if(fresh && from >= 0) moves[part] = moves[from], origins[part] = origins[from];
        printf("average distance: %Lf, %d points\n", dist, isize(points));
        }
      stage_done("aligning");
      
      R.set_moves(r, moves, origins);
      if(passages.size()) {
        // the center, a point on the other side, and the ends
        vector<int> seam_ids, seam_parts;
        for(auto& p: passages) {
          for(int k: {p.k, p.k2, gpu_ids_at(r.first, r.qty, p.a), gpu_ids_at(r.first, r.qty, p.b)}) seam_ids.push_back(k), seam_parts.push_back(p.parts[0]);
          seam_ids.push_back(p.k); seam_parts.push_back(p.parts[1]);
          }
        auto frames = R.place(r, seam_ids, seam_parts, false);
        auto sxs = R.get(0, seam_ids), sys = R.get(1, seam_ids);
        vector<vector<double>> found(g.parts);
        for(int i=0; i<isize(passages); i++) {
          auto& p = passages[i];
          auto at = [&] (int j) {
            j += 5 * i;
            lattice_point l;
            l.x = ((sxs[2*j] - sxs[10*i]) + (sxs[2*j+1] - sxs[10*i+1])) * xscale;
            l.y = R.band_y(sys[2*j], sys[2*j+1]);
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
            auto& f = found[p.parts[z]];
            f.push_back(sxs[10*i]); f.push_back(sxs[10*i+1]); f.push_back(c.y);
            for(ld v: line) f.push_back(z ? -v : v);
            gpu::flatten(f, z ? G : F);
            gpu::flatten(f, z ? F : G);
            }
          }
        vector<int> first = {0};
        vector<double> seams;
        for(auto& f: found) {
          seams.insert(seams.end(), f.begin(), f.end());
          first.push_back(seams.size() / 24);
          }
        R.set_seams(first, seams);
        }
      R.draw(r, g.s);
      
      auto places = R.place(r, vector<int>(ids.begin() + g.first_lattice, ids.begin() + g.first_lattice + g.lattice), lattice_part, true);
      for(int j=0; j<g.lattice; j++) {
        auto p = lattice[j].p;
        hyperpoint h{places[j][2], places[j][5], places[j][8]};
        // not known in the narrow branches which are too deep to compute
        if(!std::isfinite(h[0]) || !std::isfinite(h[1]) || !std::isfinite(h[2])) h = hyperpoint{0, 0, 1};
        next_lattice[p.y / lattice_step][p.x / lattice_step] = h;
        }
      next_cuts.insert(next_cuts.end(), g.cuts.begin(), g.cuts.end());
      stage_done("drawing");
      }
    gpu_regions.clear();
    R.regions.clear();
    }
  
  vector<color> pixels(SX * (size_t) SY);
  R.out.download(pixels);
  for(int y=0; y<SY; y++) std::copy_n(&pixels[y * (size_t) SX], SX, &opixels[y][0]);
  last_lattice = next_lattice;
  last_cuts = next_cuts;
  next_cuts.clear();
  first_batch = true;
  return false;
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
  bool on_gpu = false;
  #if CAP_GPU
  on_gpu = use_gpu();
  #endif
  // the last one also tells the version of this format
  int header[3] = {SX, SY, on_gpu + 4}, expected[3] = {SX, SY, on_gpu + 4};
  if(save) fwrite(header, sizeof(header), 1, f);
  else if(fread(header, sizeof(header), 1, f) != 1 || !std::equal(header, header+3, expected))
    die("this state is for other settings, or from another version: " + fname);
  // the ones of the last frame; process_frame makes them the previous ones
  transfer_list(next_lines, f, save);
  #if CAP_GPU
  if(on_gpu) {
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
  ipixels.resize2(orig_sx, orig_sy);
  opixels.resize2(SX, SY);
  map_id.resize2(SX, SY);
  
  bblack = readPng("badapple-black.png");
  bwhite = readPng("badapple-white.png");

  #if CAP_GPU
  if(!use_gpu())
  #endif
    {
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
    string command = "ffmpeg -y -i " + shell_quote(badapple_input) + skip + " -f rawvideo -pix_fmt bgra /dev/fd/" + std::to_string(tab[1]) + " 2>/dev/null </dev/null";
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
  #if CAP_GPU
  if(!use_gpu())
  #endif
    stuck_limit = 0;
  std::thread reporter;
  if(progress_interval) reporter = std::thread(progress_thread);
  
  for(int i=fbase; i<froof; i++) {
  
    // auto oipixels = ipixels;
    
    bool eof = false;
    for(int y=0; y<orig_sy; y++) if(read_all(tab[0], &ipixels[y][0], 4 * orig_sx)) eof = true;
    if(eof) { printf("the input ends at frame %d\n", i); break; }
    
    if(i == fbase) {
      // finding the first frame could take a while
      std::lock_guard<std::mutex> g(progress.lock);
      progress.start = progress.frame_start = std::chrono::steady_clock::now();
      }
    
    // if(i < 150 || i >= 180) continue;
    // if(i != 571) continue;
    printf("\n\nprocessing frame %d\n", i);
    stage_times.clear(); stage_done(nullptr);
    
    title = "Bad Apple frame " + std::to_string(i);
    
    process_frame();
    
    if(!states_to_video) for(int y=0; y<SY; y++) 
      write(tab_out[1], &opixels[y][0], 4 * SX);
    printf("written\n");
    stage_done("writing");
    printf("times:");
    for(auto& p: stage_times) printf(" %s %.3f", p.first.c_str(), p.second);
    printf("\n");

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
