// finding the regions in the frames of Bad Apple, and choosing where to cut them
// (replaces the part of the original badapple.cpp which did it pixel by pixel; see CHANGES.md)
//
// A region is a 4-connected area of one color. We need regions without holes and without too narrow passages, so they are
// cut along straight lines. A frame has millions of pixels, but the boundaries of its regions have only some tens of
// thousands, and they are all we need to choose the cuts. So, all the pixels are visited just to divide the rows into
// runs of the same color, before the first cut and after the last one.
//
// Nothing here is global, except the options, so the next frame can be prepared while the last one is still being mapped.

#include <climits>
#include <cstdint>
#include <cstring>

namespace nconf {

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

// Cuts similar to the ones in the previous frame are preferred, so that they do not flicker: they are considered to be better
// by this factor, so an existing cut remains even if it is a bit too bad to be created. 1 = choose the cuts in every frame
// separately
ld badapple_cut_memory = 2;

// Regions with fewer pixels are not mapped. In large videos, much smaller areas (compared to the image) are worth mapping,
// so this does not depend on the resolution.
int badapple_min_region = 100;

// Specks (4-connected areas on the other side than what is around them) with fewer pixels than this are ignored;
// -1 = the same proportion as 4 pixels at the height of 360.
// Noise in the video creates many of them close to the edges, and every one is a hole which would need a cut.
int badapple_min_speck = -1;

long long sqdist(ipoint a, ipoint b) {
  long long dx = a.x - b.x, dy = a.y - b.y;
  return dx*dx + dy*dy;
  }

// a pixel of a region, and one of the directions
typedef pair<ipoint, int> direction_at;

// Indices of the two boundary points which are the farthest from each other (the first such pair, if there are many).
// They must be vertices of the convex hull.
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

// the points of a closed curve, with a binary tree of bounding boxes, so that we can quickly find the closest ones
struct point_tree {
  struct box {
    int x0, y0, x1, y1;
    void add(const box& b) { x0 = min(x0, b.x0); y0 = min(y0, b.y0); x1 = max(x1, b.x1); y1 = max(y1, b.y1); }
    };

  vector<ipoint> points;
  int leaves = 0;
  vector<box> boxes;    // 1 is the root, 2*i and 2*i+1 are the children of i, and the last 'leaves' have 8 points each
  static const int leaf_size = 8;

  void build() {
    int needed = (size(points) + leaf_size - 1) / leaf_size;
    for(leaves = 1; leaves < needed; leaves *= 2) ;
    const int inf = 1 << 28;
    boxes.assign(2 * leaves, box{inf, inf, -inf, -inf});
    for(int i=0; i<isize(points); i++) {
      auto p = points[i];
      boxes[leaves + i / leaf_size].add({p.x, p.y, p.x, p.y});
      }
    for(int i=leaves-1; i>=1; i--) boxes[i] = boxes[2*i], boxes[i].add(boxes[2*i+1]);
    }

  static long long dist(const box& a, const box& b) {
    long long dx = max(0, max(a.x0 - b.x1, b.x0 - a.x1)), dy = max(0, max(a.y0 - b.y1, b.y0 - a.y1));
    return dx*dx + dy*dy;
    }
  };

// the closest pair of points of two curves
struct closest_points {
  const point_tree& A;
  const point_tree& B;
  long long best;     // only look for pairs closer than this
  int a = -1, b = -1;  // indices in the points of A and B, or -1 if there is no such pair

  closest_points(const point_tree& _A, const point_tree& _B, long long limit = 1ll << 60) :
    A(_A), B(_B), best(limit) { search(1, 1); }

  void search(int i, int j) {
    if(point_tree::dist(A.boxes[i], B.boxes[j]) >= best) return;
    bool leaf_a = i >= A.leaves, leaf_b = j >= B.leaves;
    if(leaf_a && leaf_b) {
      const int L = point_tree::leaf_size;
      int a0 = (i - A.leaves) * L, b0 = (j - B.leaves) * L;
      for(int u=a0; u<min(a0+L, isize(A.points)); u++) for(int v=b0; v<min(b0+L, isize(B.points)); v++) {
        auto d = sqdist(A.points[u], B.points[v]);
        if(d < best) best = d, a = u, b = v;
        }
      return;
      }
    // divide the larger one, and start with the closer half
    auto length = [] (const point_tree::box& b) { return max(b.x1 - b.x0, b.y1 - b.y0); };
    bool divide_a = !leaf_a && (leaf_b || length(A.boxes[i]) >= length(B.boxes[j]));
    int i1 = divide_a ? 2*i : i, j1 = divide_a ? j : 2*j, i2 = divide_a ? 2*i+1 : i, j2 = divide_a ? j : 2*j+1;
    if(point_tree::dist(A.boxes[i2], B.boxes[j2]) < point_tree::dist(A.boxes[i1], B.boxes[j1]))
      std::swap(i1, i2), std::swap(j1, j2);
    search(i1, j1); search(i2, j2);
    }
  };

// a cut in the previous frame, or in the current one; 'deep' ones were necessary because of the precision
struct cut_line { ipoint a, b; int s, deep, used; };

// a region without holes, after making all the cuts; it could be cut again only if it is too deep
struct found_region {
  int s;                 // the side: 0 (black) or 1 (white)
  ipoint first;          // the first pixel, in the reading order
  int size;
  // the boundary: every step of going around it (either there is another region in this direction, or we go there)
  vector<direction_at> outer;
  // pairs of indices in outer such that we get from one to the other one by going straight, and the distances
  vector<array<int, 3>> facing;
  // can it be still cut, and the best way to do it
  bool can_cut;
  ipoint cl1, cl2;
  // the range in region_runs
  int first_run, runs;
  };

struct region_finder {

  // For every pixel: 0 or 1 is its side; the pixels of the cuts, and the ones at the edges of the image, do not belong to
  // any region. Thus, adjacent pixels are in the same region if these numbers are the same.
  static const unsigned char is_cut = 2, is_edge = 4, is_marked = 8;
  vector<unsigned char> cell;

  // directions used when going around the boundaries, as bits
  vector<unsigned char> seen;

  // the pixels x0..x1-1 in the row y
  struct run { int y, x0, x1, id; };
  vector<run> runs;         // in the reading order; id is the first run in the same component
  vector<int> row_start;    // the first run in every row
  vector<int> area;         // for the first runs of components

  // the results
  vector<found_region> regions;
  vector<run> region_runs;  // for every region, all of its runs; id is the number of pixels in the runs before this one
  vector<cut_line> lines;

  vector<cut_line> last_lines;
  int cuts;                 // the number of cuts made since the last time we have computed 'runs'

  // what to write to the log
  string log;

  template<class... T> void say(const char *format, T... t) {
    char buf[300];
    snprintf(buf, sizeof(buf), format, t...);
    log += buf;
    }

  unsigned char& at(ipoint p) { return cell[p.y * (size_t) SX + p.x]; }

  // --- preparing the sides ---

  void set_sides(const vector<color>& colors) {
    size_t qty = SX * (size_t) SY;
    cell.resize(qty);
    if(seen.size() != qty) seen.assign(qty, 0);
    parallel_for(SX * SY, [&] (int from, int to) {
      const color *c = colors.data();
      unsigned char *res = cell.data();
      // the green component
      for(int i=from; i<to; i++) res[i] = (c[i] >> 15) & 1;
      });
    remove_specks();
    for(int y=0; y<SY; y++) for(int x=0; x<SX; x++) {
      if(x == 2 && y >= 2 && y < SY-2) x = max(2, SX-2);
      if(x < SX) at({x, y}) = is_edge;
      }
    }

  // change the side of the specks (see badapple_min_speck)
  void remove_specks() {
    int limit = badapple_min_speck >= 0 ? badapple_min_speck : int(4 * size_factor() * size_factor() + .5);
    if(limit < 2) return;

    // The first pixel of a speck is different than the ones to the left and above. Specks at the edge of the image are left
    // alone, as they could be larger objects entering it.
    int threads = thread_count(SX * SY);
    vector<vector<int>> candidates(threads);
    in_threads(threads, [&] (int t) {
      for(int y=max<int>(1, (long long) SY*t/threads); y<int((long long) SY*(t+1)/threads); y++) {
        const unsigned char *row = &cell[y * (size_t) SX], *up = row - SX;
        for(int x=1; x<SX; x++) if(row[x] != row[x-1] && row[x] != up[x]) candidates[t].push_back(y * SX + x);
        }
      });

    // 'seen' is 1 for the current area, and 2 for the ones which are known to be large
    vector<int> area, touched;
    int qty = 0, total = 0;
    const int dirs[4] = {1, -SX, -1, SX};
    for(auto& cs: candidates) for(int c: cs) {
      int s = cell[c];
      // this could have changed when removing the previous ones
      if(seen[c] || cell[c-1] == s || cell[c-SX] == s) continue;
      area = {c};
      seen[c] = 1;
      bool small = true;
      for(int i=0; i<isize(area) && small; i++) {
        int x = area[i] % SX, y = area[i] / SX;
        if(x == 0 || y == 0 || x == SX-1 || y == SY-1) { small = false; break; }
        for(int d: dirs) {
          int p = area[i] + d;
          if(cell[p] != s || seen[p] == 1) continue;
          if(seen[p] == 2) { small = false; break; }
          seen[p] = 1;
          area.push_back(p);
          if(isize(area) >= limit) { small = false; break; }
          }
        }
      for(int p: area) seen[p] = small ? 0 : 2;
      if(!small) { touched.insert(touched.end(), area.begin(), area.end()); continue; }
      for(int p: area) cell[p] = !s;
      qty++; total += area.size();
      }
    for(int p: touched) seen[p] = 0;
    if(qty) say("removed %d specks, %d pixels\n", qty, total);
    }

  // --- dividing the image into runs ---

  void find_runs() {
    int threads = thread_count(SX * SY);
    vector<vector<run>> found(threads);
    row_start.assign(SY + 1, 0);
    in_threads(threads, [&] (int t) {
      auto& f = found[t];
      for(int y=(long long) SY*t/threads; y<int((long long) SY*(t+1)/threads); y++) {
        size_t before = f.size();
        const unsigned char *row = &cell[y * (size_t) SX];
        for(int x=0; x<SX; ) {
          int x0 = x;
          unsigned char c = row[x++];
          // most of them are long
          uint64_t all = c * 0x0101010101010101ull, now;
          while(x + 8 <= SX && (memcpy(&now, row + x, 8), now == all)) x += 8;
          while(x < SX && row[x] == c) x++;
          if(c < 2) f.push_back({y, x0, x, 0});
          }
        row_start[y+1] = f.size() - before;
        }
      });
    runs.clear();
    for(auto& f: found) runs.insert(runs.end(), f.begin(), f.end());
    for(int y=0; y<SY; y++) row_start[y+1] += row_start[y];

    // connect them
    int n = size(runs);
    for(int i=0; i<n; i++) runs[i].id = i;
    auto root = [&] (int i) { while(runs[i].id != i) i = runs[i].id = runs[runs[i].id].id; return i; };
    for(int y=1; y<SY; y++) for(int i=row_start[y-1], j=row_start[y]; i<row_start[y] && j<row_start[y+1]; ) {
      auto &a = runs[i], &b = runs[j];
      if(a.x0 < b.x1 && b.x0 < a.x1 && at({a.x0, y-1}) == at({b.x0, y})) {
        int ra = root(i), rb = root(j);
        if(ra != rb) runs[max(ra, rb)].id = min(ra, rb);
        }
      if(a.x1 < b.x1) i++; else j++;
      }
    area.assign(n, 0);
    for(int i=0; i<n; i++) {
      // the ones before are already final
      runs[i].id = runs[runs[i].id].id;
      area[runs[i].id] += runs[i].x1 - runs[i].x0;
      }
    cuts = 0;
    }

  // --- boundaries ---

  // a component to be processed; the first contour is the outer one, and the other ones are holes
  struct piece { ipoint first; int size; vector<vector<direction_at>> contours; };

  static bool later(const piece& a, const piece& b) { return b.first < a.first; }

  // go around the boundary, starting from the given pixel and the direction leading outside
  vector<direction_at> trace(ipoint p, int d) {
    vector<direction_at> res;
    auto start = p; int start_d = d;
    const int dirs[4] = {1, -SX, -1, SX};
    int k = p.y * SX + p.x;
    const int s = cell[k];
    do {
      res.emplace_back(p, d);
      seen[k] |= 1 << d;
      if(cell[k + dirs[d]] == s) p += dv[d], k += dirs[d], d = (d+3) & 3;
      else d = (d+1) & 3;
      }
    while(!(p == start && d == start_d));
    return res;
    }

  void forget(const vector<direction_at>& contour) { for(auto& c: contour) seen[c.first.y * (size_t) SX + c.first.x] = 0; }

  // is there a boundary here?
  bool leads_outside(const direction_at& c) { return at(c.first + dv[c.second]) != at(c.first); }

  // the number of pixels inside; negative for holes
  int area_inside(const vector<direction_at>& contour) {
    int res = 0;
    for(auto& c: contour) if(!(c.second & 1) && leads_outside(c)) res += c.second ? -c.first.x : c.first.x + 1;
    return res;
    }

  // --- making the cuts ---

  // How much the cut from a to b is similar to one of the previous ones, from 0 (none) to 1 (the same). Each of them can be
  // followed by one cut only, otherwise we would get more and more parallel cuts; use = true if we have chosen this one.
  ld similar_to_last(ipoint a, ipoint b, int s, bool only_deep = false, bool use = false) {
    ld best = 0;
    cut_line *which = nullptr;
    if(badapple_cut_memory <= 1) return best;
    auto dist = [] (ipoint p, ipoint q) { return sqrt(ld(sqdist(p, q))); };
    for(auto& l: last_lines) if(l.s == s && !l.used && (l.deep || !only_deep)) {
      ld limit = similarity_limit(l);
      if(abs(l.a.x + l.b.x - a.x - b.x) > 2 * limit) continue;
      ld d = min(max(dist(a, l.a), dist(b, l.b)), max(dist(a, l.b), dist(b, l.a)));
      if(1 - d / limit > best) best = 1 - d / limit, which = &l;
      }
    if(use && which) which->used = true;
    return best;
    }

  // the ends can move by this in one frame
  static ld similarity_limit(const cut_line& l) { return 8 * size_factor() + sqrt(ld(sqdist(l.a, l.b))) / 4; }

  static ld memory_factor(ld similarity) { return 1 + (badapple_cut_memory - 1) * similarity; }

  // call f for the points of a line
  template<class F> static void draw_line(ipoint a, ipoint b, const F& f) {
    int steps = max(1, max(abs(b.x - a.x), abs(b.y - a.y))) * 2;
    ipoint last(-1, -1);
    for(int it=0; it<=steps; it++) {
      ipoint p(a.x + (long long)(b.x - a.x) * it / steps, a.y + (long long)(b.y - a.y) * it / steps);
      if(!(p == last)) f(p);
      last = p;
      }
    }

  // cut along this line, adding the pixels which do not belong to the region anymore to 'removed'
  void remove_line(ipoint a, ipoint b, int s, bool deep, vector<ipoint>& removed) {
    say("removing line from %d,%d to %d,%d\n", a.x, a.y, b.x, b.y);
    lines.push_back({a, b, s, deep, false});
    cuts++;
    int width = badapple_cut ? badapple_cut : int(3 * size_factor() + .5);
    int lo = -(width-1)/2, hi = width/2;

    // the ends of the line could also cover some pixels of another region, so take only what is connected to the center
    vector<ipoint> marked, queue;
    draw_line(a, b, [&] (ipoint p) {
      for(int y=max(p.y+lo, 0); y<=min(p.y+hi, SY-1); y++) for(int x=max(p.x+lo, 0); x<=min(p.x+hi, SX-1); x++) {
        auto& c = at({x, y});
        if(c == s) c = is_marked, marked.emplace_back(x, y);
        }
      });
    auto add = [&] (ipoint p) { auto& c = at(p); if(c == is_marked) c = is_cut, queue.push_back(p); };
    draw_line(a, b, add);
    for(int i=0; i<isize(queue); i++) for(auto d: dv) add(queue[i] + d);
    for(auto p: marked) if(at(p) == is_marked) at(p) = s;
    removed.insert(removed.end(), queue.begin(), queue.end());
    }

  // what is left after removing these pixels
  void add_pieces(const vector<ipoint>& removed, int s, vector<piece>& todo) {
    vector<piece> res;
    bool holes = false;
    for(auto p: removed) for(int d=0; d<4; d++) {
      auto q = p + dv[d];
      if(at(q) != s || (seen[q.y * (size_t) SX + q.x] >> (d^2) & 1)) continue;
      piece P;
      P.contours.push_back(trace(q, d^2));
      auto& contour = P.contours[0];
      P.size = area_inside(contour);
      if(P.size < 0) holes = true;
      set_start(P);
      res.push_back(std::move(P));
      }
    for(auto& P: res) forget(P.contours[0]);
    // This could happen only if some of the cuts cross each other. In this case, we will find the components again.
    if(holes) return;
    for(auto& P: res) if(P.size >= max(badapple_min_region, 1)) {
      todo.push_back(std::move(P));
      std::push_heap(todo.begin(), todo.end(), later);
      }
    }

  // start the contour from the first pixel
  void set_start(piece& P) {
    auto& c = P.contours[0];
    auto best = c.begin();
    for(auto it = c.begin(); it != c.end(); ++it) if(leads_outside(*it) && *it < *best) best = it;
    // the very first one does not have to lead outside
    if(!leads_outside(*best)) for(auto it = c.begin(); it != c.end(); ++it)
      if(leads_outside(*it) && (!leads_outside(*best) || *it < *best)) best = it;
    std::rotate(c.begin(), best, c.end());
    P.first = c[0].first;
    }

  // Cut all the holes at once. Every one is connected to the outside, or to another hole, by the shortest lines possible
  // (this is a minimum spanning tree).
  void remove_holes(const piece& P, int s, vector<ipoint>& removed) {
    int components = size(P.contours);
    vector<point_tree> trees(components);
    for(int c=0; c<components; c++) {
      auto& pts = trees[c].points;
      for(auto& e: P.contours[c]) if((pts.empty() || !(pts.back() == e.first)) && (!c || leads_outside(e))) pts.push_back(e.first);
      trees[c].build();
      }

    // The components have to be connected in the order of dist, but finding all of the distances exactly would be a waste of
    // time, so first we have only lower bounds.
    struct connection { ld dist; int ca, cb; bool exact; ipoint a, b; };
    auto worse = [] (const connection& a, const connection& b) { return a.dist > b.dist; };
    vector<connection> heap;
    for(int a=0; a<components; a++) for(int b=a+1; b<components; b++)
      heap.push_back({ld(point_tree::dist(trees[a].boxes[1], trees[b].boxes[1])), a, b, false, {}, {}});

    auto value = [&] (ipoint a, ipoint b) {
      ld factor = memory_factor(similar_to_last(a, b, s));
      return sqdist(a, b) / (factor * factor);
      };

    // continue the lines from the previous frame, if possible
    if(badapple_cut_memory > 1) for(auto& l: last_lines) if(l.s == s && !l.used) {
      struct place { int component, index; };
      vector<place> ends[2];
      ld limit = similarity_limit(l);
      for(int z: {0, 1}) {
        point_tree single;
        single.points = { z ? l.b : l.a };
        single.build();
        for(int c=0; c<components; c++) {
          closest_points found(trees[c], single, (long long)(limit * limit) + 1);
          if(found.a >= 0) ends[z].push_back({c, found.a});
          }
        }
      for(auto a: ends[0]) for(auto b: ends[1]) if(a.component != b.component) {
        auto point = [&] (place p, int shift) {
          auto& pts = trees[p.component].points;
          return pts[((p.index + shift) % isize(pts) + isize(pts)) % isize(pts)];
          };
        // move the ends along the boundaries as long as this makes the line better
        auto a1 = a, b1 = b;
        ld now = value(point(a1, 0), point(b1, 0));
        for(bool better = true; better; ) {
          better = false;
          for(int shift: {1, -1, 2, -2, 5, -5, 12, -12}) for(int z: {0, 1}) {
            ld v = value(point(a1, z ? 0 : shift), point(b1, z ? shift : 0));
            if(v < now) now = v, (z ? b1 : a1).index += shift, better = true;
            }
          }
        auto pa = point(a1, 0), pb = point(b1, 0);
        bool inside = true;
        draw_line(pa, pb, [&] (ipoint p) { if(at(p) != s) inside = false; });
        if(!inside) continue;
        if(a1.component > b1.component) std::swap(a1, b1), std::swap(pa, pb);
        heap.push_back({now, a1.component, b1.component, true, pa, pb});
        }
      }

    std::make_heap(heap.begin(), heap.end(), worse);
    vector<int> up(components);
    for(int i=0; i<components; i++) up[i] = i;
    auto root = [&] (int i) { while(up[i] != i) i = up[i] = up[up[i]]; return i; };
    vector<connection> chosen;
    while(heap.size() && isize(chosen) < components - 1) {
      std::pop_heap(heap.begin(), heap.end(), worse);
      auto c = heap.back(); heap.pop_back();
      int ra = root(c.ca), rb = root(c.cb);
      if(ra == rb) continue;
      if(!c.exact) {
        closest_points found(trees[c.ca], trees[c.cb]);
        c.a = trees[c.ca].points[found.a]; c.b = trees[c.cb].points[found.b];
        c.exact = true; c.dist = value(c.a, c.b);
        heap.push_back(c);
        std::push_heap(heap.begin(), heap.end(), worse);
        continue;
        }
      up[ra] = rb;
      chosen.push_back(c);
      }
    for(auto& c: chosen) {
      similar_to_last(c.a, c.b, s, false, true);
      remove_line(c.b, c.a, s, false, removed);
      }
    say("removed %d holes\n", components - 1);
    }

  // --- choosing the cuts of a region without holes ---

  // buckets for find_facing
  vector<int> bucket_start, bucket, index_at;

  // For every step with direction 0 or 1, go straight in the opposite direction, until there is a step with that direction.
  // We will never leave the region this way, so this is the closest one in the same row or column.
  void find_facing(found_region& R) {
    auto& outer = R.outer;
    int os = size(outer);
    vector<array<int, 2>> partner(os);
    for(int axis: {0, 1}) {
      auto line = [&] (ipoint p) { return axis ? p.x : p.y; };
      // how far we have gone to the left, or down
      auto position = [&] (ipoint p) { return axis ? p.y : -p.x; };
      int lo = INT_MAX, hi = INT_MIN;
      for(auto& o: outer) lo = min(lo, line(o.first)), hi = max(hi, line(o.first));
      bucket_start.assign(hi - lo + 2, 0);
      for(auto& o: outer) if(o.second == axis + 2) bucket_start[line(o.first) - lo + 1]++;
      for(int i=0; i<=hi-lo; i++) bucket_start[i+1] += bucket_start[i];
      bucket.resize(bucket_start.back());
      index_at = bucket_start;
      for(int i=0; i<os; i++) if(outer[i].second == axis + 2) bucket[index_at[line(outer[i].first) - lo]++] = i;
      auto before = [&] (int i, int j) { return position(outer[i].first) < position(outer[j].first); };
      for(int i=0; i<=hi-lo; i++) sort(bucket.begin() + bucket_start[i], bucket.begin() + bucket_start[i+1], before);
      for(int i=0; i<os; i++) if(outer[i].second == axis) {
        int l = line(outer[i].first) - lo;
        auto end = bucket.begin() + bucket_start[l+1], it = std::lower_bound(bucket.begin() + bucket_start[l], end, i, before);
        if(it == end) die("cannot find the other side of the region");
        partner[i] = {*it, position(outer[*it].first) - position(outer[i].first)};
        }
      }
    R.facing.clear();
    for(int i=0; i<os; i++) if(outer[i].second < 2) R.facing.push_back({i, partner[i][0], partner[i][1]});
    }

  // cut this piece, or add it to the regions
  void process(piece&& P, vector<piece>& todo) {
    int s = at(P.first);
    say("point %d,%d has side %d, number of points: %d, %d holes\n", P.first.x, P.first.y, s, P.size, isize(P.contours) - 1);
    vector<ipoint> removed;
    if(P.contours.size() > 1) {
      remove_holes(P, s, removed);
      add_pieces(removed, s, todo);
      return;
      }

    found_region R;
    R.s = s; R.first = P.first; R.size = P.size;
    R.outer = std::move(P.contours[0]);
    find_facing(R);

    // find the best cut
    ld bestval = HUGE_VAL;
    // the best cut again, but preferring the previous ones; it is made if the value is less than 1
    ld preferred = HUGE_VAL;
    ipoint pcl1, pcl2;
    bool pdeep = false;
    const ld ratio = cut_ratio_for(R.size);
    int os = size(R.outer);

    for(auto [i, j, dist]: R.facing) {
      int idist = abs(i - j);
      if(idist > os/2) idist = os - idist;
      if(!idist) continue;
      ld val = ld(dist+1) / idist;
      auto a = R.outer[i].first, b = R.outer[j].first;

      // most cuts are too bad to matter, whatever was in the previous frame
      if(val * min<ld>(ratio, 20) < badapple_cut_memory) {
        ld pval = val * ratio / memory_factor(similar_to_last(a, b, s));
        bool deep = false;
        // a branch which was too deep is still cut off, even if it is now a bit less deep
        if(pval >= 1 && val < .05) {
          ld similarity = similar_to_last(a, b, s, true);
          if(similarity > 0) deep = true, pval = val * 20 / memory_factor(similarity);
          }
        if(pval < preferred) preferred = pval, pcl1 = a, pcl2 = b, pdeep = deep;
        }

      if(val < bestval) bestval = val, R.cl1 = a, R.cl2 = b;
      }
    say("boundary of length %d, best cut %.4f, cut ratio = %.1f\n", os, double(bestval), double(ratio));

    if(preferred < 1) {
      similar_to_last(pcl1, pcl2, s, false, true);
      remove_line(pcl1, pcl2, s, pdeep, removed);
      add_pieces(removed, s, todo);
      return;
      }
    R.can_cut = bestval * 20 < 1;
    regions.push_back(std::move(R));
    }

  // continue until there is nothing to cut; the regions which we already have are not changed
  void find_regions() {
    while(true) {
      find_runs();
      std::map<ipoint, int> known;
      for(int i=0; i<isize(regions); i++) known[regions[i].first] = i;

      vector<int> new_id(runs.size(), -1);
      vector<piece> todo;
      for(int i=0; i<isize(runs); i++) {
        auto& r = runs[i];
        if(area[r.id] < max(badapple_min_region, 1)) continue;
        ipoint p(r.x0, r.y);
        if(r.id == i) {
          if(known.count(p)) continue;
          new_id[i] = size(todo);
          // the directions are checked in this order; there is nothing above the first run
          piece P;
          P.first = p; P.size = area[i];
          P.contours.push_back(trace(p, r.x1 == r.x0 + 1 ? 0 : 1));
          todo.push_back(std::move(P));
          }
        // every hole is to the left of some run
        else if(new_id[r.id] >= 0 && !(seen[p.y * (size_t) SX + p.x] >> 2 & 1))
          todo[new_id[r.id]].contours.push_back(trace(p, 2));
        }
      if(todo.empty()) break;
      for(auto& P: todo) for(auto& c: P.contours) forget(c);

      std::make_heap(todo.begin(), todo.end(), later);
      while(todo.size()) {
        std::pop_heap(todo.begin(), todo.end(), later);
        auto P = std::move(todo.back()); todo.pop_back();
        process(std::move(P), todo);
        }
      // otherwise, the runs have to be found again
      if(!cuts) break;
      }
    collect_runs();
    }

  // prepare region_runs
  void collect_runs() {
    std::map<ipoint, int> which;
    for(int i=0; i<isize(regions); i++) which[regions[i].first] = i, regions[i].runs = 0;
    vector<int> region_of(runs.size(), -1);
    for(int i=0; i<isize(runs); i++) {
      auto& r = runs[i];
      if(r.id != i) region_of[i] = region_of[r.id];
      else {
        auto it = which.find(ipoint(r.x0, r.y));
        if(it == which.end()) continue;
        region_of[i] = it->second;
        if(area[i] != regions[it->second].size) die("the boundary of a region does not agree with its area");
        }
      if(region_of[i] >= 0) regions[region_of[i]].runs++;
      }
    int at = 0;
    vector<int> position;
    for(auto& R: regions) R.first_run = at, position.push_back(at), at += R.runs;
    region_runs.resize(at);
    for(int i=0; i<isize(runs); i++) if(region_of[i] >= 0) region_runs[position[region_of[i]]++] = runs[i];
    int total = 0;
    for(auto& r: region_runs) r.id = total, total += r.x1 - r.x0;
    }

  // find the regions of a new frame; 'previous' contains the cuts made in the last one
  void start(const vector<color>& colors, const vector<cut_line>& previous) {
    log = "";
    last_lines = previous;
    lines.clear(); regions.clear();
    set_sides(colors);
    find_regions();
    }

  // the number of the given pixel of the given region, in region_runs, or -1
  int find_pixel(const found_region& R, ipoint p) const {
    auto b = region_runs.begin() + R.first_run, e = b + R.runs;
    auto it = std::upper_bound(b, e, p, [] (ipoint p, const run& r) { return p.y != r.y ? p.y < r.y : p.x < r.x0; });
    if(it == b) return -1;
    --it;
    return it->y == p.y && p.x < it->x1 ? it->id + p.x - it->x0 : -1;
    }

  // and the other way around
  ipoint pixel_at(int id) const {
    auto it = std::upper_bound(region_runs.begin(), region_runs.end(), id, [] (int id, const run& r) { return id < r.id; });
    --it;
    return ipoint(it->x0 + id - it->id, it->y);
    }

  // call f for all the pixels of the given region
  template<class F> void for_pixels(const found_region& R, const F& f) const {
    for(int i=R.first_run; i<R.first_run+R.runs; i++) {
      auto& r = region_runs[i];
      for(int x=r.x0; x<r.x1; x++) f(ipoint(x, r.y));
      }
    }

  // --- regions which are too deep ---
  // these functions only make the cuts; after that, remove the region from the list, and call find_regions

  // the best cut according to 'process'
  void cut_anywhere(const found_region& R) {
    vector<ipoint> removed;
    similar_to_last(R.cl1, R.cl2, R.s, false, true);
    remove_line(R.cl1, R.cl2, R.s, true, removed);
    }

  // Cut off the branches containing the given points. e0 and e1 are the ends of the band, as indices in outer.
  void cut_branches(const found_region& R, const vector<ipoint>& points, int e0, int e1) {
    int os = size(R.outer);
    std::map<direction_at, int> index_of;
    for(int i=0; i<os; i++) index_of.emplace(R.outer[i], i);

    // the lines are not drawn until we know all of them
    vector<pair<ipoint, ipoint>> chosen;
    vector<char> gone(os, false);
    for(auto point: points) {
      // the closest place in the boundary
      int at = -1, best_dist = 0;
      for(int d=0; d<4; d++) {
        int dist = 0;
        auto p = point;
        while(this->at(p + dv[d]) == R.s) p += dv[d], dist++;
        auto it = index_of.find({p, d});
        if(it != index_of.end() && (at < 0 || dist < best_dist)) at = it->second, best_dist = dist;
        }
      if(at < 0 || gone[at]) continue;
      // the best cut which has this place on one side, and the ends of the band on the other side
      ld bestval = .05;
      int from = -1, to = -1;
      for(auto& f: R.facing) {
        int i = min(f[0], f[1]), j = max(f[0], f[1]);
        auto inside = [&] (int k) { return k >= i && k < j; };
        if(inside(e0) != inside(e1) || inside(at) == inside(e0)) continue;
        ld val = ld(f[2] + 1) / (inside(at) ? j - i : os - (j - i));
        if(val >= bestval * badapple_cut_memory) continue;
        val /= memory_factor(similar_to_last(R.outer[f[0]].first, R.outer[f[1]].first, R.s));
        if(val < bestval) bestval = val, from = f[0], to = f[1];
        }
      if(from < 0) continue;
      chosen.emplace_back(R.outer[from].first, R.outer[to].first);
      similar_to_last(chosen.back().first, chosen.back().second, R.s, false, true);
      int i = min(from, to), j = max(from, to);
      bool side = at >= i && at < j;
      for(int k=0; k<os; k++) if((k >= i && k < j) == side) gone[k] = true;
      }
    vector<ipoint> removed;
    for(auto& c: chosen) remove_line(c.first, c.second, R.s, true, removed);
    if(chosen.empty()) cut_anywhere(R);
    }
  };

}
