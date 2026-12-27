// to make the Bad Apple video
// the orig video: https://www.youtube.com/watch?v=P9EZy8ZzlVU
// making of: https://www.youtube.com/watch?v=NGixk6jVVNM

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

// with a larger ratio, regions are still cut if some points have the band coordinate larger than this,
// because ld is not precise enough there
const ld max_depth = 33;

// regions with fewer pixels are not mapped; 0 = the same proportion as 100 pixels at the height of 360
int badapple_min_region = 0;

// how long the parts of processing a frame take
std::map<string, double> stage_times;

// add the time since the last call to the given stage
void stage_done(const char *what) {
  static auto last = std::chrono::steady_clock::now();
  auto now = std::chrono::steady_clock::now();
  if(what) stage_times[what] += std::chrono::duration<double>(now - last).count();
  last = now;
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

// the closest pair of points from the two lists (the first one, if there are many)

pair<ipoint, ipoint> closest_pair(const vector<ipoint>& as, const vector<ipoint>& bs) {
  vector<pair<ipoint, int>> sorted;
  for(int i=0; i<isize(bs); i++) sorted.emplace_back(bs[i], i);
  // operator< compares y first
  sort(sorted.begin(), sorted.end());
  
  long long best = 1ll << 60;
  pair<ipoint, ipoint> res;
  for(auto a: as) {
    long long abest = best;
    int index = -1;
    auto consider = [&] (const pair<ipoint, int>& b) {
      long long dy = b.first.y - a.y;
      if(dy * dy > abest) return false;
      auto dist = sqdist(a, b.first);
      if(dist < abest || (dist == abest && index >= 0 && b.second < index)) abest = dist, index = b.second;
      return true;
      };
    auto mid = std::lower_bound(sorted.begin(), sorted.end(), make_pair(a, -1));
    for(auto it = mid; it != sorted.end() && consider(*it); ++it) ;
    for(auto it = mid; it != sorted.begin() && consider(*(it-1)); --it) ;
    if(index >= 0) best = abest, res = {a, bs[index]};
    }
  return res;
  }

#if CAP_GPU
bool use_gpu() { return solver == solver_type::gpu; }
void gpu_add_region(const vector<ipoint>& pixels, int s, bool can_cut, ipoint cl1, ipoint cl2);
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

void remove_line(ipoint a, ipoint b, int s) {
  printf("removing line from %d,%d to %d,%d\n", a.x, a.y, b.x, b.y);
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
    vector<ipoint> outer_points;
    for(auto& o: outer) outer_points.push_back(o.first);
    auto [cl2, cl1] = closest_pair(outer_points, inner);
    remove_line(cl1, cl2, s);
    return;
    }
  
  // find the best cut
  ld bestval = HUGE_VAL;
  ipoint cl1, cl2;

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
      
      int idist = abs(i - j);
      
      if(idist > os/2) idist = os - idist;

      if(!idist) continue;
      ld val = ld(dist+1) / idist;
      if(val >= bestval) continue;

      bestval = val, cl1 = oxy, cl2 = xy, ii = i, ij = j;
      }
    printf("indices = %d,%d\n", ii, ij);
    }

  if(bestval * badapple_cut_ratio >= 1) {
    bool can_cut = bestval * 20 < 1;
    #if CAP_GPU
    if(use_gpu()) { gpu_add_region(origpixels, s, can_cut, cl1, cl2); return; }
    #endif
    if(process_after_split(origpixels, s, can_cut)) return;
    printf("too deep, needs to be cut\n");
    }
  
  remove_line(cl1, cl2, s);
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
  
  which_side = {2};
  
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
      
      if(pixels.size() < (badapple_min_region ? badapple_min_region : 100 * size_factor() * size_factor())) {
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

struct gpu_region {
  int s, sideno;
  bool can_cut;
  ipoint cl1, cl2;       // where to cut if necessary
  int first_sample, samples, first_lattice, lattice;
  bool failed;
  };

gpu::renderer *gpu_renderer;
stencil_system gpu_system;
vector<gpu_region> gpu_regions;
vector2<type_only> gpu_types;
vector2<int> gpu_ids;

// we need the previous locations only for the pixels with both coordinates divisible by this
int lattice_step;
vector2<hyperpoint> last_lattice, next_lattice;

void gpu_init() {
  gpu_renderer = new gpu::renderer;
  gpu_renderer->set_periods(zebra_matrices);
  gpu_renderer->set_image(0, bblack);
  gpu_renderer->set_image(1, bwhite);
  gpu_types.resize2(SX, SY);
  gpu_ids.resize2(SX, SY);
  lattice_step = int(8 * size_factor() + .5);
  last_lattice.resize2(SX / lattice_step + 1, SY / lattice_step + 1);
  for(auto& row: last_lattice) for(auto& p: row) p = {0, 0, 1};
  next_lattice = last_lattice;
  }

void gpu_add_region(const vector<ipoint>& pixels, int s, bool can_cut, ipoint cl1, ipoint cl2) {
  if(gpu_regions.empty()) gpu_system = stencil_system();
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
  r.s = s; r.sideno = sideno; r.can_cut = can_cut; r.cl1 = cl1; r.cl2 = cl2;
  gpu_regions.push_back(r);

  for(int y=lo1.y; y<=hi1.y; y++) for(int x=lo1.x; x<=hi1.x; x++) gpu_types[y][x].type = ptype::outside;
  }

// Find how to move the image of the region so that it is similar to the previous frame. In choose_best_shift
// the attempts are done one by one, here they are done in groups.
transmatrix gpu_choose_shift(int points) {
  auto eps = [&] () { return (rand() % 10000 - 4999.5) / 10000; };
  transmatrix best = xpush(0);
  if((badapple_flags & 1) || !points) return best;
  double best_dist = HUGE_VAL;
  vector<transmatrix> attempts;
  auto evaluate = [&] {
    auto res = gpu_renderer->evaluate(attempts, points);
    for(int i=0; i<isize(res); i++) if(res[i] < best_dist) best_dist = res[i], best = attempts[i];
    attempts.clear();
    // keep it close to the center, where the computations are accurate
    fixmatrix(best);
    best = reperiod(best, zebra_matrices);
    };

  // every point is equivalent to one in this distance from the center (its cosh is given)
  const ld range = 6.7;
  for(int i=0; i<12000; i++) {
    ld r = acosh(1 + (range - 1) * (eps() + .5));
    attempts.push_back(mul(spin(2 * M_PI * eps()), mul(xpush(r), spin(2 * M_PI * eps()))));
    }
  evaluate();
  const int groups = 20;
  for(int g=0; g<groups; g++) {
    ld size = exp(-g * 6. / groups);
    for(int i=0; i<400; i++) {
      auto T = spin(M_PI/2 * eps() * size);
      if(i & 1) T = mul(T, mul(xpush(eps() * size), ypush(eps() * size)));
      attempts.push_back(mul(best, T));
      }
    evaluate();
    }
  printf("average distance: %f, %d points\n", best_dist / points, points);
  return best;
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
      S.nei[k] = S.nei[k+shift];
      for(auto& n: S.nei[k]) if(n >= 0) n -= shift;
      for(int t: {0, 1}) S.diag[t][k] = S.diag[t][k+shift], S.rhs[t][k] = S.rhs[t][k+shift];
      }
    r.first = at; at += r.qty;
    regs[qty] = r; gpu_regions[qty] = gpu_regions[i]; qty++;
    }
  regs.resize(qty); gpu_regions.resize(qty);
  S.points.resize(at); S.nei.resize(at);
  for(int t: {0, 1}) S.diag[t].resize(at), S.rhs[t].resize(at);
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
    R.solve_y(gpu_system);
    stage_done("solving");
    
    for(int i=0; i<isize(gpu_regions); i++) {
      auto& r = R.regions[i];
      auto& g = gpu_regions[i];
      g.failed = false;
      if(r.depth > gpu::max_depth && g.can_cut) {
        printf("region of %d points has depth %Lf, needs to be cut\n", r.qty, r.depth);
        sideno = g.sideno;
        remove_line(g.cl1, g.cl2, g.s);
        g.failed = more_cuts = true;
        }
      }
    if(more_cuts) {
      gpu_remove_failed();
      return true;
      }

    R.solve_x();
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
      struct lattice_point { ipoint p; ld x, y; };
      vector<lattice_point> lattice;
      for(int j=g.first_lattice; j<g.first_lattice+g.lattice; j++)
        lattice.push_back({gpu_system.points[ids[j]], ((xs[2*j] - r.xcenter) + xs[2*j+1]) * acos(ld(-1)) / r.cscale, R.band_y(ys[2*j], ys[2*j+1])});
      
      // choose the best points, as in choose_best
      auto bad_of = [&] (const lattice_point& l) {
        ld y = 2 * ys[2*(g.first_lattice + (&l - &lattice[0]))] - 1;
        return y*y + pow(l.x / acos(ld(-1)), 2) / 2;
        };
      vector<pair<ld, int>> order;
      for(auto& l: lattice) order.emplace_back(bad_of(l), &l - &lattice[0]);
      sort(order.begin(), order.end());
      order.resize(lattice.empty() ? 0 : (lattice.size() + 2) / 3);
      
      vector<double> points;
      for(auto o: order) {
        auto& l = lattice[o.second];
        auto& mem = last_lattice[l.p.y / lattice_step][l.p.x / lattice_step];
        for(ld v: {l.x, l.y, mem[0], mem[1], mem[2]}) points.push_back(v);
        }
      R.points.upload(points);
      
      stage_done("preparing alignment");
      auto T = gpu_choose_shift(size(order));
      stage_done("aligning");
      auto places = R.draw(r, T, g.s, vector<int>(ids.begin() + g.first_lattice, ids.begin() + g.first_lattice + g.lattice));
      
      for(int j=0; j<g.lattice; j++) {
        auto p = lattice[j].p;
        next_lattice[p.y / lattice_step][p.x / lattice_step] = hyperpoint{places[3*j], places[3*j+1], places[3*j+2]};
        }
      stage_done("drawing");
      }
    gpu_regions.clear();
    R.regions.clear();
    }
  
  vector<color> pixels(SX * (size_t) SY);
  R.out.download(pixels);
  for(int y=0; y<SY; y++) std::copy_n(&pixels[y * (size_t) SX], SX, &opixels[y][0]);
  last_lattice = next_lattice;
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
  int header[3] = {SX, SY, on_gpu}, expected[3] = {SX, SY, on_gpu};
  if(save) fwrite(header, sizeof(header), 1, f);
  else if(fread(header, sizeof(header), 1, f) != 1 || !std::equal(header, header+3, expected))
    die("this state is for other settings: " + fname);
  #if CAP_GPU
  if(on_gpu) transfer_rows(last_lattice, f, save);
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
  
  for(int i=fbase; i<froof; i++) {
  
    // auto oipixels = ipixels;
    
    bool eof = false;
    for(int y=0; y<orig_sy; y++) if(read_all(tab[0], &ipixels[y][0], 4 * orig_sx)) eof = true;
    if(eof) { printf("the input ends at frame %d\n", i); break; }
    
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

    if(!badapple_png) continue;
    printf("test export\n");
    for(int y=0; y<SY; y++)
    for(int x=0; x<SX; x++)
      bout[y][x] = opixels[y][x] | 0xFF000000;
    char tformat[100]; sprintf(tformat, "testing%05d.png", i);
    writePng(tformat, bout);
    }
  
  if(badapple_save != "") transfer_state(badapple_save, true);
  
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
