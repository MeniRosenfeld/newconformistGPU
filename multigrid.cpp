// solving the linear systems with the conjugate gradient method, preconditioned by multigrid
// (not a part of the original newconformist; see CHANGES.md)
//
// The points in every 2x2 block are merged into one point of a coarser grid, and so on, until
// the system is very small. Only the points which are connected inside the block are merged: if two
// limbs are separated by a thin gap, they stay separate in all the coarser grids too. Thus, there
// may be many points in one place, and each of them needs an explicit list of neighbors.
//
// This is just a preconditioner, so single precision is sufficient, which is good for GPUs.
// Everything here is used by the CPU solver ('-solver multigrid'); gpu.cpp uses the same hierarchy.

namespace nconf {

struct mg_level {
  int n = 0;
  int width = 0;                    // the maximal number of neighbors
  vector<int> nei;                  // width per point, those after -1 are not used
  vector<float> weight;             // conductances, width per point (level 0: empty, they are 1)
  vector<ipoint> at;
  vector<float> extra[2];           // conductances to the points with known values, for X and Y
  vector<float> inv[2];             // 1 / diagonal
  vector<int> parent;               // in the next level; empty in the last one
  vector<int> child_start, child;   // indices in the previous level
  };

const int mg_smoothing = 3;         // degree of the Chebyshev polynomials
const float mg_ratio = 6;           // ratio of the eigenvalues targeted by them

struct mg_hierarchy {
  vector<mg_level> levels;

  // compute inv from the other values
  void init_inverse(mg_level& L) {
    for(int i: {0, 1}) {
      L.inv[i].resize(L.n);
      parallel_for(L.n, [&] (int from, int to) { for(int k=from; k<to; k++) {
        float d = L.extra[i][k];
        for(int j=0; j<L.width; j++) {
          if(L.nei[k * L.width + j] < 0) { if(L.weight.empty()) continue; else break; }
          d += L.weight.empty() ? 1 : L.weight[k * L.width + j];
          }
        L.inv[i][k] = d > 0 ? 1/d : 0;
        } });
      }
    }

  void build(const stencil_system& sys) {
    levels.clear();
    levels.emplace_back();
    auto& L = levels[0];
    L.n = size(sys.nei);
    L.width = 4;
    L.nei.resize(4 * (size_t) L.n);
    L.at = sys.points;
    for(int i: {0, 1}) L.extra[i].resize(L.n);
    parallel_for(L.n, [&] (int from, int to) { for(int k=from; k<to; k++) {
      int qty = 0;
      for(int j=0; j<4; j++) {
        int k2 = sys.nei[k][j];
        L.nei[4*(size_t)k+j] = k2;
        if(k2 >= 0) qty++;
        }
      for(int i: {0, 1}) L.extra[i][k] = sys.diag[i][k] - qty;
      } });
    init_inverse(L);
    while(coarsen()) ;
    }

  // add the next level; returns false if there is nothing left to connect
  bool coarsen() {
    mg_level C;
    auto& L = levels.back();

    // The points are ordered by y (in every region separately), so every row of blocks is a range of indices, both here
    // and in C. Each thread gets a number of whole rows, and it does not need the results of the other threads.
    vector<int> first = {0}, coarse_first;
    int threads = thread_count(L.n);
    for(int t=1; t<threads; t++) {
      int k = max<int>(first.back() + 1, (long long) L.n * t / threads);
      while(k < L.n && (L.at[k].y >> 1) == (L.at[k-1].y >> 1)) k++;
      if(k < L.n) first.push_back(k);
      }
    first.push_back(L.n);
    threads = size(first) - 1;

    // find the connected components inside the blocks; the neighbors have similar indices, so
    // these trees are very shallow
    vector<int> root(L.n), qty(threads, 0);
    auto find = [&] (int a) { while(root[a] != a) a = root[a] = root[root[a]]; return a; };
    in_threads(threads, [&] (int t) { for(int k=first[t]; k<first[t+1]; k++) {
      root[k] = k;
      auto p = L.at[k];
      for(int j=0; j<L.width; j++) {
        int k2 = L.nei[k * (size_t) L.width + j];
        if(k2 < 0 && !L.weight.empty()) break;
        if(k2 < 0 || k2 > k) continue;
        auto p2 = L.at[k2];
        if((p.x >> 1) != (p2.x >> 1) || (p.y >> 1) != (p2.y >> 1)) continue;
        int a = find(k), b = find(k2);
        if(a < b) root[b] = a; else root[a] = b;
        }
      }
      for(int k=first[t]; k<first[t+1]; k++) if(root[k] == k) qty[t]++;
      });

    for(int t=0; t<threads; t++) coarse_first.push_back(C.n), C.n += qty[t];
    coarse_first.push_back(C.n);

    L.parent.resize(L.n);
    C.at.resize(C.n);
    in_threads(threads, [&] (int t) {
      int at = coarse_first[t];
      for(int k=first[t]; k<first[t+1]; k++) {
        int r = find(k);
        if(r == k) {
          C.at[at] = ipoint(L.at[k].x >> 1, L.at[k].y >> 1);
          L.parent[k] = at++;
          }
        else L.parent[k] = L.parent[r];
        }
      });

    if(C.n == L.n) {
      bool connected = false;
      for(int k=0; k<L.n; k++) for(int j=0; j<L.width; j++) if(L.nei[k * (size_t) L.width + j] >= 0) connected = true;
      if(!connected) { L.parent.clear(); return false; }
      }

    C.child_start.assign(C.n + 1, 0);
    C.child.resize(L.n);
    in_threads(threads, [&] (int t) {
      int c0 = coarse_first[t], c1 = coarse_first[t+1];
      vector<int> pos(c1 - c0 + 1, 0);
      for(int k=first[t]; k<first[t+1]; k++) pos[L.parent[k] - c0 + 1]++;
      pos[0] = first[t];
      for(int c=c0; c<c1; c++) pos[c-c0+1] += pos[c-c0], C.child_start[c+1] = pos[c-c0+1];
      for(int k=first[t]; k<first[t+1]; k++) C.child[pos[L.parent[k] - c0]++] = k;
      });

    // On a grid with twice larger cells, there are twice fewer connections of twice smaller
    // conductance than what we get by adding them, hence the factor of 1/2.
    for(C.width = 8; !connect(L, C); C.width *= 2) ;

    for(int i: {0, 1}) {
      C.extra[i].assign(C.n, 0);
      in_threads(threads, [&] (int t) {
        for(int k=first[t]; k<first[t+1]; k++) C.extra[i][L.parent[k]] += L.extra[i][k];
        // The known values of Y are along the whole boundary, but for X, they are just single points,
        // and we have an extra resistance around them.
        for(int c=coarse_first[t]; c<coarse_first[t+1]; c++) {
          auto& e = C.extra[i][c];
          e = i ? e / 2 : e / (1 + .11f * e);
          }
        });
      }
    init_inverse(C);
    levels.push_back(std::move(C));
    return true;
    }

  // find the neighbors in C; returns false if some point has more than C.width of them
  bool connect(const mg_level& L, mg_level& C) {
    size_t W = C.width;
    C.nei.assign(C.n * W, -1);
    C.weight.assign(C.n * W, 0);
    std::atomic<bool> ok(true);
    parallel_for(C.n, [&] (int from, int to) { for(int c=from; c<to; c++) {
      int *nei = &C.nei[c * W];
      float *weight = &C.weight[c * W];
      size_t qty = 0;
      for(int i=C.child_start[c]; i<C.child_start[c+1]; i++) {
        int k = C.child[i];
        for(int j=0; j<L.width; j++) {
          int k2 = L.nei[k * (size_t) L.width + j];
          if(k2 < 0) { if(L.weight.empty()) continue; else break; }
          int c2 = L.parent[k2];
          if(c2 == c) continue;
          size_t at = 0;
          while(at < qty && nei[at] != c2) at++;
          if(at == W) { ok = false; return; }
          if(at == qty) nei[qty++] = c2;
          weight[at] += L.weight.empty() ? .5f : L.weight[k * (size_t) L.width + j] / 2;
          }
        }
      } });
    return ok;
    }

  // --- the CPU version of the multigrid cycle ---

  struct work { vector<float> x, b, r, d; };
  vector<work> temp;

  // r = b - Ax
  void residual(const mg_level& L, int i, const vector<float>& x, const vector<float>& b, vector<float>& r) {
    r.resize(L.n);
    size_t W = L.width;
    if(L.weight.empty()) {
      for(int k=0; k<L.n; k++) {
        float s = b[k] - L.extra[i][k] * x[k];
        for(size_t j=0; j<W; j++) { int k2 = L.nei[k*W+j]; if(k2 >= 0) s += x[k2] - x[k]; }
        r[k] = s;
        }
      }
    else for(int k=0; k<L.n; k++) {
      float s = b[k] - L.extra[i][k] * x[k];
      for(size_t j=0; j<W; j++) { int k2 = L.nei[k*W+j]; if(k2 < 0) break; s += L.weight[k*W+j] * (x[k2] - x[k]); }
      r[k] = s;
      }
    }

  // improve w.x; zero = it is known to be 0 now
  void smooth(const mg_level& L, int i, work& w, bool zero) {
    const float hi = 2, lo = hi / mg_ratio, mid = (hi + lo) / 2, sigma = (hi + lo) / (hi - lo);
    float rho = 1 / sigma;
    w.d.assign(L.n, 0);
    for(int m=0; m<mg_smoothing; m++) {
      float da = 0, ra = 1 / mid;
      if(m) { float rho1 = 1 / (2 * sigma - rho); da = rho * rho1; ra = 4 * rho1 / (hi - lo); rho = rho1; }
      if(zero && !m) w.r = w.b; else residual(L, i, w.x, w.b, w.r);
      for(int k=0; k<L.n; k++) w.d[k] = da * w.d[k] + ra * w.r[k] * L.inv[i][k], w.x[k] += w.d[k];
      }
    }

  // improve the solution of the given level, from temp[l].b to temp[l].x
  void cycle(int l, int i) {
    if(size(temp) < size(levels)) temp.resize(levels.size());
    auto& L = levels[l];
    auto& w = temp[l];
    w.x.assign(L.n, 0);
    if(l == isize(levels) - 1) {
      for(int k=0; k<L.n; k++) w.x[k] = w.b[k] * L.inv[i][k];
      return;
      }
    smooth(L, i, w, true);
    residual(L, i, w.x, w.b, w.r);
    auto& cw = temp[l+1];
    cw.b.assign(levels[l+1].n, 0);
    for(int k=0; k<L.n; k++) cw.b[L.parent[k]] += w.r[k];
    cycle(l+1, i);
    for(int k=0; k<L.n; k++) w.x[k] += cw.x[L.parent[k]];
    smooth(L, i, w, false);
    }
  };

struct multigrid_backend : solver_backend {
  mg_hierarchy mg;
  const stencil_system *sys;
  int current;

  void analyze(const stencil_system& s) override { sys = &s; mg.build(s); }
  void factorize(const stencil_system&, int i) override { current = i; }

  void solve(const vector<double>& rhs, vector<double>& x) override {
    int N = size(rhs), i = current;
    x.assign(N, 0);
    vector<double> r = rhs, p(N, 0), q(N);
    double start = 0, rz = 0;
    for(double v: r) start += v * v;
    if(!start) return;
    // the residuals may be out of the range of float
    double scale = 1 / sqrt(start);
    mg.temp.resize(size(mg.levels));
    auto& w = mg.temp[0];
    w.b.resize(N);
    int iter = 0;
    for(double now = start; now > 1e-20 * start; iter++) {
      if(iter == 300) { printf("warning: multigrid does not converge\n"); break; }
      for(int k=0; k<N; k++) w.b[k] = r[k] * scale;
      mg.cycle(0, i);
      double rz1 = 0, pq = 0;
      for(int k=0; k<N; k++) rz1 += r[k] * w.x[k];
      double beta = iter ? rz1 / rz : 0; rz = rz1;
      for(int k=0; k<N; k++) p[k] = w.x[k] + beta * p[k];
      for(int k=0; k<N; k++) {
        double s = sys->diag[i][k] * p[k];
        for(int k2: sys->nei[k]) if(k2 >= 0) s -= p[k2];
        q[k] = s; pq += s * p[k];
        }
      double alpha = rz / pq;
      now = 0;
      for(int k=0; k<N; k++) x[k] += alpha * p[k], r[k] -= alpha * q[k], now += r[k] * r[k];
      }
    printf("  multigrid: %d iterations\n", iter);
    }
  };

}
