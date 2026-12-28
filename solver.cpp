// solving the linear systems for the harmonic coordinates
// (not a part of the original newconformist; see CHANGES.md)
//
// Every inner point has at most 4 neighbors, and its value is the average of theirs
// (missing neighbors are not counted, and crossing the cut of a ring adds +1 or -1).
// Multiplying each row by its number of neighbors turns this into
//
//   diag[k] * x[k] - sum(x[j] for j in nei[k]) = rhs[k]
//
// which is symmetric positive definite, once every connected component has a point with
// a known value. The X and Y systems have the same 'nei' and differ only in 'diag' and
// 'rhs', so a direct solver has to analyze the structure only once.
//
// A backend sees only stencil_system: it knows nothing about shapes, sides or images.

#include <atomic>
#include <chrono>
#include <csignal>
#include <future>
#include <mutex>
#include <thread>

#if CAP_CHOLMOD
#include <suitesparse/cholmod.h>
#endif

namespace nconf {

// call f(0), ..., f(qty-1), each in its own thread

template<class F> void in_threads(int qty, const F& f) {
  vector<std::thread> threads;
  for(int t=1; t<qty; t++) threads.emplace_back([&f, t] { f(t); });
  f(0);
  for(auto& t: threads) t.join();
  }

// how many threads to use for n points; more would not help much, as they would wait for the memory
int thread_count(int n) {
  static const int available = max(1, min<int>(std::thread::hardware_concurrency(), 8));
  return min(available, n / 20000 + 1);
  }

// call f(from, to) for ranges covering 0..n-1

template<class F> void parallel_for(int n, const F& f) {
  int threads = thread_count(n);
  in_threads(threads, [&] (int t) { f(int((long long) n * t / threads), int((long long) n * (t+1) / threads)); });
  }

struct stencil_system {
  vector<ipoint> points;           // the location of every unknown
  vector<array<int, 4>> nei;       // unknowns in the directions dv[0..3], -1 if none
  vector<double> diag[2];          // for X and Y; these are small integers
  vector<ld> rhs[2];               // for X and Y
  // keeps the memory
  void clear() { points.clear(); nei.clear(); for(int i: {0, 1}) diag[i].clear(), rhs[i].clear(); }
  };

struct solver_backend {
  virtual ~solver_backend() {}
  // called once per system
  virtual void analyze(const stencil_system& sys) = 0;
  // prepare to solve for X (0) or Y (1)
  virtual void factorize(const stencil_system& sys, int i) = 0;
  // solve for the given right hand side, using the last factorization
  virtual void solve(const vector<double>& rhs, vector<double>& x) = 0;
  // solve for X (0) or Y (1), as precisely as possible
  virtual void solve_precisely(const stencil_system& sys, int i, vector<ld>& x);
  };

// The known value of Y in a point which is neither inner nor in the boundary.
ld known_y(const datapoint& p) { return p.x[1]; }

// Number the unknowns in the given rectangle, and list the equations, adding them to the ones already
// in sys. This has to agree with build_equations. The array ids is used temporarily.

template<class Map> void add_to_system(Map& ptmap, vector2<int>& ids, stencil_system& sys, ipoint lo, ipoint hi) {
  int first = size(sys.points);
  for(int y=lo.y; y<=hi.y; y++)
  for(int x=lo.x; x<=hi.x; x++)
    if(inner(ptmap[y][x].type)) ids[y][x] = size(sys.points), sys.points.emplace_back(x, y);
  
  int N = size(sys.points);
  sys.nei.resize(N);
  for(int i: {0, 1}) sys.diag[i].resize(N), sys.rhs[i].resize(N);
  
  parallel_for(N - first, [&] (int from, int to) { for(int k=first+from; k<first+to; k++) {
    auto xy = sys.points[k];
    auto type = ptmap[xy].type;
    int xp = 0, yp = 0, bw = edge_boundary ? 2 : 1;
    ld bx = 0, by = 0;
    for(int d=0; d<4; d++) {
      auto& p2 = ptmap[xy + dv[d]];
      sys.nei[k][d] = inner(p2.type) ? ids[xy + dv[d]] : -1;
      if(inner(p2.type) || infinitary(p2.type)) xp++;
      if(p2.type == ptype::right_inf) bx += 1;
      if(type == ptype::inside_left_up && p2.type == ptype::inside_left_down) bx += 1;
      if(type == ptype::inside_left_down && p2.type == ptype::inside_left_up) bx -= 1;
      yp += (p2.type == ptype::top || p2.type == ptype::bottom || infinitary(p2.type)) ? bw : 1;
      if(p2.type == ptype::bottom) by += bw;
      else if(infinitary(p2.type)) by += bw * .5;
      else if(p2.type != ptype::top && !inner(p2.type)) by += known_y(p2);
      }
    sys.diag[0][k] = xp; sys.rhs[0][k] = bx;
    sys.diag[1][k] = yp; sys.rhs[1][k] = by;
    } });
  }

void build_system(pointmap& ptmap, stencil_system& sys) {
  vector2<int> ids;
  ids.resize2(SX, SY);
  add_to_system(ptmap, ids, sys, ipoint(0, 0), ipoint(SX-1, SY-1));
  int N = size(sys.points);

  // X is determined only up to a constant in components not touching left_inf or right_inf
  // (e.g., in rings), so set it to 0 at one point
  vector<char> visited(N, false);
  vector<int> component;
  for(int s=0; s<N; s++) if(!visited[s]) {
    component = {s}; visited[s] = true;
    bool known = false;
    for(int j=0; j<isize(component); j++) {
      int k = component[j], qty = 0;
      for(int k2: sys.nei[k]) if(k2 >= 0) {
        qty++;
        if(!visited[k2]) visited[k2] = true, component.push_back(k2);
        }
      if(sys.diag[0][k] > qty) known = true;
      }
    if(!known) sys.diag[0][s]++;
    }
  }

// Nested dissection: find a row or column which splits the points into roughly equal parts,
// and eliminate it after both parts. Since the points are on a grid, this is much faster than
// the general graph partitioning, and the result is about as good.

struct dissection {
  const vector<ipoint>& points;
  vector<int> order, buf, cnt[2];
  
  dissection(const vector<ipoint>& p) : points(p) {
    order.resize(size(p)); buf.resize(size(p));
    for(int i=0; i<isize(order); i++) order[i] = i;
    split(0, size(order));
    }
  
  void split(int from, int to) {
    int n = to - from;
    if(n <= 4) return;
    
    ipoint lo = points[order[from]], hi = lo;
    for(int i=from; i<to; i++) {
      auto p = points[order[i]];
      lo.x = min(lo.x, p.x); hi.x = max(hi.x, p.x);
      lo.y = min(lo.y, p.y); hi.y = max(hi.y, p.y);
      }
    cnt[0].assign(hi.x - lo.x + 1, 0);
    cnt[1].assign(hi.y - lo.y + 1, 0);
    for(int i=from; i<to; i++) {
      auto p = points[order[i]];
      cnt[0][p.x - lo.x]++; cnt[1][p.y - lo.y]++;
      }
    
    // the cost of a cut is its length, with a penalty for unbalanced parts
    double bestcost = HUGE_VAL;
    int axis = 0, at = 0;
    for(int a: {0, 1}) {
      int before = 0;
      for(int j=0; j<isize(cnt[a]); j++) {
        int c = cnt[a][j], after = n - before - c;
        if(before && after) {
          double b = double(max(before, after)) / n;
          double cost = (c + .5) / (1.001 - b);
          if(cost < bestcost) bestcost = cost, axis = a, at = j;
          }
        before += c;
        }
      }
    if(bestcost == HUGE_VAL) return;
    
    auto part_of = [&] (int id) {
      int v = axis ? points[id].y - lo.y : points[id].x - lo.x;
      return v < at ? 0 : v > at ? 1 : 2;
      };
    int pos[4] = {from, from, from, from};
    for(int i=from; i<to; i++) for(int q=part_of(order[i]); q<3; q++) pos[q+1]++;
    int mid1 = pos[1], mid2 = pos[2];
    for(int i=from; i<to; i++) buf[pos[part_of(order[i])]++] = order[i];
    std::copy(buf.begin() + from, buf.begin() + to, order.begin() + from);
    
    split(from, mid1);
    split(mid1, mid2);
    }
  };

#if CAP_CHOLMOD
// supernodal Cholesky decomposition from SuiteSparse

struct cholmod_backend : solver_backend {
  cholmod_common cc;
  cholmod_sparse *A = nullptr;
  cholmod_factor *L = nullptr;
  
  cholmod_backend() {
    cholmod_l_start(&cc);
    cc.nmethods = 1;
    cc.method[0].ordering = CHOLMOD_GIVEN;
    cc.supernodal = CHOLMOD_SUPERNODAL;
    }
  
  ~cholmod_backend() {
    cholmod_l_free_factor(&L, &cc);
    cholmod_l_free_sparse(&A, &cc);
    cholmod_l_finish(&cc);
    }
  
  void check(const char *where) {
    if(cc.status != CHOLMOD_OK) die(string("CHOLMOD failed: ") + where + ", status " + std::to_string(cc.status));
    }
  
  void analyze(const stencil_system& sys) override {
    int N = size(sys.nei);
    size_t entries = N;
    for(int k=0; k<N; k++) for(int k2: sys.nei[k]) if(k2 > k) entries++;
    A = cholmod_l_allocate_sparse(N, N, entries, false, true, -1, CHOLMOD_REAL, &cc);
    check("allocate");
    auto Ap = (int64_t*) A->p, Ai = (int64_t*) A->i;
    auto Ax = (double*) A->x;
    int64_t at = 0;
    for(int k=0; k<N; k++) {
      Ap[k] = at;
      Ai[at] = k; Ax[at++] = 1;
      for(int k2: sys.nei[k]) if(k2 > k) Ai[at] = k2, Ax[at++] = -1;
      }
    Ap[N] = at;
    dissection dis(sys.points);
    vector<int64_t> perm(dis.order.begin(), dis.order.end());
    L = cholmod_l_analyze_p(A, perm.data(), nullptr, 0, &cc);
    check("analyze");
    }
  
  void factorize(const stencil_system& sys, int i) override {
    auto Ap = (int64_t*) A->p;
    auto Ax = (double*) A->x;
    for(int k=0; k<isize(sys.nei); k++) Ax[Ap[k]] = sys.diag[i][k];
    cholmod_l_factorize(A, L, &cc);
    check("factorize");
    }
  
  void solve(const vector<double>& rhs, vector<double>& x) override {
    cholmod_dense b;
    b.nrow = b.nzmax = b.d = size(rhs); b.ncol = 1;
    b.x = (void*) rhs.data(); b.z = nullptr;
    b.xtype = CHOLMOD_REAL; b.dtype = CHOLMOD_DOUBLE;
    auto res = cholmod_l_solve(CHOLMOD_A, L, &b, &cc);
    check("solve");
    auto rx = (double*) res->x;
    x.assign(rx, rx + size(rhs));
    cholmod_l_free_dense(&res, &cc);
    }
  };
#endif

enum class solver_type { builtin, multigrid, cholmod, gpu };

#if CAP_CHOLMOD
solver_type solver = solver_type::cholmod;
#else
solver_type solver = solver_type::builtin;
#endif

void set_solver(const string& s) {
  if(s == "builtin") solver = solver_type::builtin;
  else if(s == "multigrid") solver = solver_type::multigrid;
  #if CAP_GPU
  else if(s == "gpu") solver = solver_type::gpu;
  #endif
  #if CAP_CHOLMOD
  else if(s == "cholmod") solver = solver_type::cholmod;
  #endif
  else die("unknown solver, or not compiled in: " + s);
  }

int max_refinements = 5;

// Backends work in double precision, but points deep in long and thin limbs differ from
// the ideal boundary by less than that. Thus, we compute the residuals in ld, and use the
// backend again to find the corrections.

void refined_solve(solver_backend& backend, const stencil_system& sys, int i, vector<ld>& x) {
  int N = size(sys.nei);
  x.assign(N, 0);
  // the actual solution is x + low
  vector<ld> low(N, 0);
  vector<double> r(sys.rhs[i].begin(), sys.rhs[i].end()), dx;
  double last = HUGE_VAL;
  for(int iter=0; iter<=max_refinements; iter++) {
    backend.solve(r, dx);
    double change = 0;
    for(double d: dx) change = max(change, std::abs(d));
    if(isnan(change)) die("solver failed");
    if(iter) printf("  refinement %d: largest change %.2e\n", iter, change);
    // no longer converging, we have reached the limit of precision
    if(iter && change > last / 2) break;
    for(int k=0; k<N; k++) {
      ld add = low[k] + dx[k], sum = x[k] + add, part = sum - x[k];
      low[k] = (x[k] - (sum - part)) + (add - part);
      x[k] = sum;
      }
    if(change < 1e-22) break;
    last = change;
    if(iter == max_refinements) break;
    for(int k=0; k<N; k++) {
      // neighbors have similar values, so (almost) nothing is lost when we start with the differences
      ld res = sys.rhs[i][k], reslow = 0;
      double others = sys.diag[i][k];
      for(int k2: sys.nei[k]) if(k2 >= 0) res += x[k2] - x[k], reslow += low[k2] - low[k], others--;
      r[k] = (res - others * x[k]) + (reslow - others * low[k]);
      }
    }
  }

void solver_backend::solve_precisely(const stencil_system& sys, int i, vector<ld>& x) {
  factorize(sys, i);
  refined_solve(*this, sys, i, x);
  }

void computemap_sparse(pointmap& ptmap, solver_backend& backend) {
  auto start = std::chrono::steady_clock::now();
  auto report = [&] (const char *what) {
    auto now = std::chrono::steady_clock::now();
    printf("  %s: %.3f s\n", what, std::chrono::duration<double>(now - start).count());
    start = now;
    };

  stencil_system sys;
  build_system(ptmap, sys);
  report("building the system");
  printf("Solving for %d points\n", isize(sys.points));
  if(sys.points.empty()) return;
  backend.analyze(sys);
  report("analysis");
  vector<ld> x;
  for(int i: {0, 1}) {
    backend.solve_precisely(sys, i, x);
    report("solution");
    for(int k=0; k<isize(x); k++) ptmap[sys.points[k]].x[i] = x[k];
    }
  }

}
