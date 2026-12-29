// The code executed on the GPU. This is included in gpu.cpp as a string, and compiled when the
// program is run, as either OpenCL C or CUDA C++; the macros below hide the differences.
// (not a part of the original newconformist; see CHANGES.md)
//
// Every kernel is executed for k = 0..n-1, where n is its first parameter. The types of the other ones have to
// match the arguments given to 'run' in gpu.cpp exactly.
R"KERNELS(
#ifdef USE_CUDA
#define KERNEL extern "C" __global__ void
#define FN __device__ static inline
#define GLOBAL
#define START int k = blockIdx.x * blockDim.x + threadIdx.x; if(k >= n) return;
#define INCREASE(p) atomicAdd(p, 1)
typedef unsigned int uint;
#else
#pragma OPENCL EXTENSION cl_khr_fp64 : enable
#define KERNEL __kernel void
#define FN static inline
#define GLOBAL __global
#define START int k = get_global_id(0); if(k >= n) return;
#define INCREASE(p) atomic_inc(p)
#endif

// --- numbers represented as a sum of two doubles ---

typedef struct { double hi, lo; } dd;

FN dd two_sum(double a, double b) {
  dd r;
  r.hi = a + b;
  double t = r.hi - a;
  r.lo = (a - (r.hi - t)) + (b - t);
  return r;
  }

FN dd dd_add(dd a, dd b) {
  dd s = two_sum(a.hi, b.hi), t = two_sum(a.lo, b.lo);
  s.lo += t.hi; s = two_sum(s.hi, s.lo);
  s.lo += t.lo; return two_sum(s.hi, s.lo);
  }

FN dd dd_mul(dd a, double b) {
  double p = a.hi * b;
  return two_sum(p, fma(a.hi, b, -p) + a.lo * b);
  }

FN dd make_dd(double hi, double lo) { dd r; r.hi = hi; r.lo = lo; return r; }

FN dd dd_sub(dd a, dd b) { return dd_add(a, make_dd(-b.hi, -b.lo)); }

// --- setting up the equations; see add_to_system in solver.cpp ---
// The locations of the unknowns are given as y * 65536 + x.

// runs: the first pixel (as y * sx + x), the number of pixels, and the number of the first one
KERNEL number_pixels(int n, GLOBAL const int *runs, int sx, GLOBAL int *ids, GLOBAL uint *at) {
  START
  int pixel = runs[3*k], qty = runs[3*k+1], id = runs[3*k+2];
  uint start = (uint) (pixel / sx) * 65536 + pixel % sx;
  for(int i=0; i<qty; i++) ids[pixel+i] = id+i, at[id+i] = start+i;
  }

// this is wrong at the boundaries of regions, but the next kernel corrects it
KERNEL find_neighbors(int n, int sx, GLOBAL const uint *at, GLOBAL const int *ids, GLOBAL int *nei) {
  START
  size_t pixel = (size_t) (at[k] >> 16) * sx + (at[k] & 65535), i = 4 * (size_t) k;
  nei[i] = ids[pixel+1]; nei[i+1] = ids[pixel-sx]; nei[i+2] = ids[pixel-1]; nei[i+3] = ids[pixel+sx];
  }

#define AT_BOTTOM -2
#define AT_TOP -3
#define AT_LEFT_END -4
#define AT_RIGHT_END -5

// boundary: the pixel, and the direction + 4 * type, where the type is one of the values above without the sign
KERNEL set_boundary(int n, GLOBAL const int *boundary, GLOBAL const int *ids, GLOBAL int *nei) {
  START
  int b = boundary[2*k+1];
  nei[4 * (size_t) ids[boundary[2*k]] + (b & 3)] = -(b >> 2);
  }

// bw is the weight of the boundary; extra is what remains in diag after subtracting the number of neighbors
KERNEL make_equations(int n, float bw, GLOBAL const int *nei, GLOBAL float *xdiag, GLOBAL float *ydiag,
  GLOBAL double *xrhs, GLOBAL double *yrhs, GLOBAL float *xextra, GLOBAL float *yextra) {
  START
  float dx = 0, dy = 0, bx = 0, by = 0;
  for(int d=0; d<4; d++) {
    int t = nei[4*(size_t)k+d];
    if(t >= 0) continue;
    if(t == AT_LEFT_END || t == AT_RIGHT_END) dx += 1, by += bw * .5f;
    if(t == AT_RIGHT_END) bx += 1;
    if(t == AT_BOTTOM) by += bw;
    dy += bw;
    }
  int qty = 0;
  for(int d=0; d<4; d++) if(nei[4*(size_t)k+d] >= 0) qty++;
  xextra[k] = dx; yextra[k] = dy;
  xdiag[k] = qty + dx; ydiag[k] = qty + dy;
  xrhs[k] = bx; yrhs[k] = by;
  }

// if the equations were prepared by the CPU
KERNEL finest_extra(int n, GLOBAL const int *nei, GLOBAL const float *diag, GLOBAL float *extra) {
  START
  int qty = 0;
  for(int d=0; d<4; d++) if(nei[4*(size_t)k+d] >= 0) qty++;
  extra[k] = diag[k] - qty;
  }

// --- creating coarser grids; see mg_hierarchy::coarsen in multigrid.cpp ---
// The results are the same as there.

#define SAME_BLOCK(a, b) (!((((a) ^ (b)) >> 1) & 0x7FFF7FFF))
#define MAX_IN_BLOCK 32

// The first point in the same component of the same 2x2 block; or some other one which goes before this one, in the very
// unlikely case that there are too many of them.
KERNEL coarse_roots(int n, int W, int finest, GLOBAL const uint *at, GLOBAL const int *nei, GLOBAL int *root) {
  START
  int found[MAX_IN_BLOCK], qty = 1, best = k;
  uint where = at[k];
  found[0] = k;
  for(int i=0; i<qty; i++) {
    GLOBAL const int *ni = nei + (size_t) found[i] * W;
    for(int j=0; j<W; j++) {
      int k2 = ni[j];
      if(k2 < 0) { if(finest) continue; else break; }
      if(!SAME_BLOCK(at[k2], where)) continue;
      int known = 0;
      for(int u=0; u<qty; u++) if(found[u] == k2) known = 1;
      if(known || qty == MAX_IN_BLOCK) continue;
      found[qty++] = k2;
      if(k2 < best) best = k2;
      }
    }
  root[k] = best;
  }

// To number something consecutively, count it in groups of this size (the same as in gpu.cpp), then the CPU adds up
// the results.
#define GROUP 256
#define GROUP_LOOP(i, N) for(int i=k*GROUP; i<(k+1)*GROUP && i<N; i++)

KERNEL count_roots(int n, int N, GLOBAL const int *root, GLOBAL int *counts) {
  START
  int res = 0;
  GROUP_LOOP(i, N) if(root[i] == i) res++;
  counts[k] = res;
  }

KERNEL number_roots(int n, int N, GLOBAL const int *root, GLOBAL const int *starts, GLOBAL const uint *at,
  GLOBAL int *parent, GLOBAL uint *coarse_at) {
  START
  int c = starts[k];
  GROUP_LOOP(i, N) if(root[i] == i) {
    parent[i] = c;
    coarse_at[c++] = (at[i] >> 1) & 0x7FFF7FFF;
    }
  }

KERNEL set_parents(int n, GLOBAL const int *root, GLOBAL int *parent) {
  START
  int r = root[k];
  if(r == k) return;
  while(root[r] != r) r = root[r];
  parent[k] = parent[r];
  }

KERNEL clear_ints(int n, GLOBAL int *x) {
  START
  x[k] = 0;
  }

KERNEL count_children(int n, GLOBAL const int *parent, GLOBAL int *counts) {
  START
  INCREASE(counts + parent[k]);
  }

KERNEL sum_groups(int n, int N, GLOBAL const int *x, GLOBAL int *counts) {
  START
  int res = 0;
  GROUP_LOOP(i, N) res += x[i];
  counts[k] = res;
  }

KERNEL start_children(int n, int N, GLOBAL const int *counts, GLOBAL const int *starts, GLOBAL int *child_start) {
  START
  int at = starts[k];
  if(k == 0) child_start[0] = 0;
  GROUP_LOOP(i, N) at += counts[i], child_start[i+1] = at;
  }

// used should be cleared before; the order is random, so it has to be corrected
KERNEL list_children(int n, GLOBAL const int *parent, GLOBAL const int *child_start, GLOBAL int *used, GLOBAL int *child) {
  START
  int p = parent[k];
  child[child_start[p] + INCREASE(used + p)] = k;
  }

KERNEL sort_children(int n, GLOBAL const int *child_start, GLOBAL int *child) {
  START
  int from = child_start[k], to = child_start[k+1];
  for(int i=from+1; i<to; i++) {
    int c = child[i], j = i;
    while(j > from && child[j-1] > c) child[j] = child[j-1], j--;
    child[j] = c;
    }
  }

// W and CW are the numbers of neighbors in the finer and in the coarser grid; failed is set to 1 if CW is not enough
KERNEL connect_coarse(int n, int W, int finest, GLOBAL const int *nei, GLOBAL const float *weight, GLOBAL const int *parent,
  GLOBAL const int *child_start, GLOBAL const int *child, int CW, GLOBAL int *cnei, GLOBAL float *cweight, GLOBAL int *failed) {
  START
  GLOBAL int *cn = cnei + (size_t) k * CW;
  GLOBAL float *cw = cweight + (size_t) k * CW;
  int qty = 0;
  for(int i=child_start[k]; i<child_start[k+1]; i++) {
    size_t at = (size_t) child[i] * W;
    for(int j=0; j<W; j++) {
      int k2 = nei[at+j];
      if(k2 < 0) { if(finest) continue; else break; }
      int c = parent[k2], u = 0;
      if(c == k) continue;
      while(u < qty && cn[u] != c) u++;
      if(u == CW) { failed[0] = 1; return; }
      if(u == qty) cn[u] = c, cw[u] = 0, qty++;
      cw[u] += finest ? .5f : weight[at+j] / 2;
      }
    }
  for(; qty<CW; qty++) cn[qty] = -1, cw[qty] = 0;
  }

KERNEL coarse_extra(int n, GLOBAL const int *child_start, GLOBAL const int *child,
  GLOBAL const float *xfine, GLOBAL const float *yfine, GLOBAL float *xcoarse, GLOBAL float *ycoarse) {
  START
  float x = 0, y = 0;
  for(int i=child_start[k]; i<child_start[k+1]; i++) x += xfine[child[i]], y += yfine[child[i]];
  xcoarse[k] = x / (1 + .11f * x);
  ycoarse[k] = y / 2;
  }

KERNEL inverse_diagonal(int n, int W, int finest, GLOBAL const int *nei, GLOBAL const float *weight,
  GLOBAL const float *extra, GLOBAL float *inv) {
  START
  float d = extra[k];
  size_t at = (size_t) k * W;
  for(int j=0; j<W; j++) {
    if(nei[at+j] < 0) { if(finest) continue; else break; }
    d += finest ? 1 : weight[at+j];
    }
  inv[k] = d > 0 ? 1/d : 0;
  }

// Almost all the points are far from the boundary, and have 4 neighbors, which all have the weight of 1. The memory is the
// bottleneck, so the equations of such points are given by a single number: the neighbors are k+1, k-(link>>16), k-1,
// and k+(link&65535). For the other points, link is 0, and we have to look at the other arrays.
KERNEL make_links(int n, int W, int finest, GLOBAL const int *nei, GLOBAL const float *weight,
  GLOBAL const float *xextra, GLOBAL const float *yextra, GLOBAL uint *links) {
  START
  int qty = 0, right = 0, left = 0, up = 0, down = 0;
  size_t at = (size_t) k * W;
  links[k] = 0;
  for(int j=0; j<W; j++) {
    int k2 = nei[at+j];
    if(k2 < 0) break;
    if(!finest && weight[at+j] != 1) return;
    qty++;
    if(k2 == k+1) right = 1;
    else if(k2 == k-1) left = 1;
    else if(k2 < k) up = k - k2;
    else down = k2 - k;
    }
  if(qty != 4 || !right || !left || !up || !down || up > 65535 || down > 65535) return;
  if(xextra[k] != 0 || yextra[k] != 0) return;
  links[k] = ((uint) up << 16) | (uint) down;
  }

// --- multigrid; see multigrid.cpp ---
// weight is ignored in the finest grid, where W = 4 and any of the neighbors may be missing

#define GRID_PARAMS int W, int finest, GLOBAL const uint *links, GLOBAL const int *nei, GLOBAL const float *weight, \
  GLOBAL const float *extra, GLOBAL const float *inv
#define GRID W, finest, links, nei, weight, extra, inv

// The residual in k, where VALUE(k) is the current solution. There are several versions because the solution might be
// computed when it is needed, instead of storing it.
#define RESIDUAL(VALUE) \
  float xk = VALUE(k), s = b[k]; \
  uint link = links[k]; \
  if(link) { \
    s += VALUE(k+1) - xk; \
    s += VALUE(k-(int)(link >> 16)) - xk; \
    s += VALUE(k-1) - xk; \
    s += VALUE(k+(int)(link & 65535)) - xk; \
    return s; \
    } \
  s -= extra[k] * xk; \
  size_t at = (size_t) k * W; \
  for(int j=0; j<W; j++) { \
    int k2 = nei[at+j]; \
    if(k2 < 0) { if(finest) continue; else break; } \
    s += finest ? VALUE(k2) - xk : weight[at+j] * (VALUE(k2) - xk); \
    } \
  return s;

FN float inverse_at(int k, GLOBAL const uint *links, GLOBAL const float *inv) { return links[k] ? .25f : inv[k]; }

FN float residual_of(int k, GRID_PARAMS, GLOBAL const float *b, GLOBAL const float *x) {
  #define STORED(i) x[i]
  RESIDUAL(STORED)
  }

// after one step of smoothing from zero
FN float residual_of_first(int k, GRID_PARAMS, GLOBAL const float *b, float ra) {
  #define AFTER_FIRST(i) (ra * b[i] * inverse_at(i, links, inv))
  RESIDUAL(AFTER_FIRST)
  }

// after adding the correction from the coarser grid
FN float residual_of_corrected(int k, GRID_PARAMS, GLOBAL const float *b, GLOBAL const float *x,
  GLOBAL const int *parent, GLOBAL const float *coarse) {
  #define CORRECTED(i) (x[i] + coarse[parent[i]])
  RESIDUAL(CORRECTED)
  }

// the first two steps of smoothing, starting from zero
KERNEL smooth_start(int n, GRID_PARAMS, GLOBAL const float *b, GLOBAL float *d, GLOBAL float *xout,
  float ra0, float da, float ra) {
  START
  float ik = inverse_at(k, links, inv), x0 = ra0 * b[k] * ik;
  float dk = ra * residual_of_first(k, GRID, b, ra0) * ik + da * x0;
  d[k] = dk;
  xout[k] = x0 + dk;
  }

// add the correction, and do the first step of smoothing
KERNEL smooth_corrected(int n, GRID_PARAMS, GLOBAL const float *b, GLOBAL float *d, GLOBAL const float *x, GLOBAL float *xout,
  GLOBAL const int *parent, GLOBAL const float *coarse, float ra) {
  START
  float dk = ra * residual_of_corrected(k, GRID, b, x, parent, coarse) * inverse_at(k, links, inv);
  d[k] = dk;
  xout[k] = CORRECTED(k) + dk;
  }

// the next steps; d is not needed after the last one
KERNEL smooth(int n, GRID_PARAMS, GLOBAL const float *b, GLOBAL float *d, GLOBAL const float *x, GLOBAL float *xout,
  float da, float ra, int last) {
  START
  float dk = ra * residual_of(k, GRID, b, x) * inverse_at(k, links, inv) + da * d[k];
  if(!last) d[k] = dk;
  xout[k] = x[k] + dk;
  }

// the residual, summed over the children; the parameters are those of the finer grid
KERNEL restrict_residual(int n, GRID_PARAMS, GLOBAL const float *b, GLOBAL const float *x,
  GLOBAL const int *child_start, GLOBAL const int *child, GLOBAL float *coarse_b) {
  START
  float s = 0;
  for(int i=child_start[k]; i<child_start[k+1]; i++) s += residual_of(child[i], GRID, b, x);
  coarse_b[k] = s;
  }

// --- conjugate gradients ---
// Some of these kernels also compute a sum over all the points, as n partial sums; N is the number of points.
#define ALL_POINTS(i) for(int i=k; i<N; i+=n)

// the last step of smoothing, and the scalar product of b and the result
KERNEL smooth_last(int n, int N, GRID_PARAMS, GLOBAL const float *b, GLOBAL const float *d, GLOBAL const float *x,
  GLOBAL float *xout, float da, float ra, GLOBAL double *res) {
  START
  double s = 0;
  ALL_POINTS(i) {
    float xi = x[i] + (ra * residual_of(i, GRID, b, x) * inverse_at(i, links, inv) + da * d[i]);
    xout[i] = xi;
    s += (double) b[i] * xi;
    }
  res[k] = s;
  }

KERNEL cg_rhs(int n, GLOBAL const double *r, GLOBAL float *b, double scale) {
  START
  b[k] = r[k] * scale;
  }

// the new direction pout, q = the matrix times pout, and their scalar product
KERNEL cg_direction(int n, int N, GLOBAL const uint *links, GLOBAL const int *nei, GLOBAL const float *diag,
  GLOBAL const float *z, GLOBAL const double *p, double beta, GLOBAL double *pout, GLOBAL double *q, GLOBAL double *res) {
  START
  #define DIRECTION(i) (beta == 0 ? z[i] : z[i] + beta * p[i])
  double sum = 0;
  ALL_POINTS(i) {
    double pi = DIRECTION(i), s;
    uint link = links[i];
    if(link) {
      s = 4 * pi;
      s -= DIRECTION(i+1);
      s -= DIRECTION(i-(int)(link >> 16));
      s -= DIRECTION(i-1);
      s -= DIRECTION(i+(int)(link & 65535));
      }
    else {
      s = diag[i] * pi;
      for(int j=0; j<4; j++) { int k2 = nei[4*(size_t)i+j]; if(k2 >= 0) s -= DIRECTION(k2); }
      }
    pout[i] = pi;
    q[i] = s;
    sum += pi * s;
    }
  res[k] = sum;
  }

// update the solution and the residual; also compute its square, and b for the next iteration
// (the results go to other arrays, because replacing the numbers in the same ones was almost twice slower)
KERNEL cg_step(int n, int N, double alpha, GLOBAL const double *p, GLOBAL const double *q,
  GLOBAL const double *x, GLOBAL const double *r, GLOBAL double *xout, GLOBAL double *rout, GLOBAL float *b, double scale, GLOBAL double *res) {
  START
  double s = 0;
  ALL_POINTS(i) {
    xout[i] = x[i] + alpha * p[i];
    double ri = r[i] - alpha * q[i];
    rout[i] = ri;
    b[i] = ri * scale;
    s += ri * ri;
    }
  res[k] = s;
  }

KERNEL clear(int n, GLOBAL double *x) {
  START
  x[k] = 0;
  }

KERNEL dot_product(int n, int N, GLOBAL const double *a, GLOBAL const double *b, GLOBAL double *res) {
  START
  double s = 0;
  ALL_POINTS(i) s += a[i] * b[i];
  res[k] = s;
  }

KERNEL partial_sum(int n, int N, GLOBAL const double *a, GLOBAL double *res) {
  START
  double s = 0;
  ALL_POINTS(i) s += a[i];
  res[k] = s;
  }

// the greatest absolute value, instead of the sum
KERNEL partial_max(int n, int N, GLOBAL const double *a, GLOBAL double *res) {
  START
  double s = 0;
  ALL_POINTS(i) s = fmax(s, fabs(a[i]));
  res[k] = s;
  }

// --- solutions given as hi+lo ---

KERNEL exact_residual(int n, GLOBAL const int *nei, GLOBAL const float *diag, GLOBAL const double *rhs,
  GLOBAL const double *hi, GLOBAL const double *lo, GLOBAL double *r) {
  START
  // s is the sum of the greater parts, and rest is the sum of everything which is much smaller, including the errors of s
  double xh = hi[k], xl = lo[k], s = rhs[k], rest = 0, others = diag[k];
  for(int j=0; j<4; j++) {
    int k2 = nei[4*(size_t)k+j];
    if(k2 < 0) continue;
    dd d = two_sum(hi[k2], -xh), t = two_sum(s, d.hi);
    s = t.hi;
    rest += t.lo + d.lo + (lo[k2] - xl);
    others -= 1;
    }
  if(others != 0) {
    dd d = dd_mul(make_dd(xh, xl), -others), t = two_sum(s, d.hi);
    s = t.hi;
    rest += t.lo + d.lo;
    }
  r[k] = s + rest;
  }

KERNEL add_correction(int n, GLOBAL const double *dx, GLOBAL double *hi, GLOBAL double *lo) {
  START
  dd s = dd_add(make_dd(hi[k], lo[k]), make_dd(dx[k], 0));
  hi[k] = s.hi; lo[k] = s.lo;
  }

// the values in the given points
KERNEL gather(int n, GLOBAL const int *index, GLOBAL const double *hi, GLOBAL const double *lo, GLOBAL double *res) {
  START
  res[2*k] = hi[index[k]]; res[2*k+1] = lo[index[k]];
  }

// --- measuring the map ---

// distance of Y from the closer boundary
FN double boundary_distance(double hi, double lo, int over) {
  if(!over) return hi + lo;
  dd r = dd_sub(make_dd(1, 0), make_dd(hi, lo));
  return r.hi + r.lo;
  }

// The points closer than this to the boundary of the region, in pixels, do not matter when we check whether there are any
// points which are too deep: the tiles are too small to be visible there.
#define VISIBLE 4

FN int is_visible(GLOBAL const int *nei, int i) {
  for(int d=0; d<4; d++) {
    int j = i;
    for(int s=0; s<VISIBLE && j >= 0; s++) j = nei[4*(size_t)j+d];
    if(j < 0) return 0;
    }
  return 1;
  }

// The points chunk[c] .. chunk[c+1]-1 are divided between CHUNK_THREADS consecutive threads.
#define CHUNK_THREADS 64
#define CHUNK_LOOP(i) for(int i=chunk[k/CHUNK_THREADS]+k%CHUNK_THREADS; i<chunk[k/CHUNK_THREADS+1]; i+=CHUNK_THREADS)

// For every part of a chunk: the sums of squared differences of X and Y, which tell us how X should be scaled, the smallest
// distance of Y from the boundary in a visible point, and this point. Points close to the boundary, and to the ends of the
// band (unless this is a ring), are less accurate, so they have smaller weights.
KERNEL measure_map(int n, GLOBAL const int *chunk, GLOBAL const int *nei,
  GLOBAL const double *xhi, GLOBAL const double *xlo, GLOBAL const double *yhi, GLOBAL const double *ylo, GLOBAL double *res) {
  START
  double sx = 0, sy = 0, closest = 1;
  int where = -1;
  CHUNK_LOOP(i) {
    double x = xhi[i], y = yhi[i];
    double distance = boundary_distance(y, ylo[i], y > .5);
    if(distance < closest && is_visible(nei, i)) closest = distance, where = i;
    int right = nei[4*(size_t)i], down = nei[4*(size_t)i+3];
    if(right < 0 || down < 0) continue;
    double w = y * (1-y) * x * (1-x);
    if(w <= 0) continue;
    double x1 = xhi[right] - x, x2 = xhi[down] - x, y1 = yhi[right] - y, y2 = yhi[down] - y;
    sx += w * (x1*x1 + x2*x2);
    sy += w * (y1*y1 + y2*y2);
    }
  res[4*k] = sx; res[4*k+1] = sy; res[4*k+2] = closest; res[4*k+3] = where;
  }

// How much the solution has changed since 'checked' was stored, as distances in the hyperbolic plane: for every part of a
// chunk, the largest one. The current solution is hi+lo+dx, and it was hi+lo+checked. The points closer than limit to the
// boundary are not drawn, so they do not matter. For X, the result has to be multiplied by xscale / pi.
KERNEL measure_change(int n, GLOBAL const int *chunk, int is_y, double limit, GLOBAL const double *yhi, GLOBAL const double *ylo,
  GLOBAL const double *dx, GLOBAL const double *checked, GLOBAL double *res) {
  START
  double largest = 0;
  CHUNK_LOOP(i) {
    double change = fabs(dx[i] - checked[i]);
    dd y = make_dd(yhi[i], ylo[i]);
    if(is_y) y = dd_add(y, make_dd(dx[i], 0));
    double z = fabs(boundary_distance(y.hi, y.lo, y.hi > .5));
    if(z < limit) {
      if(!is_y || change < limit) continue;
      z = limit;
      }
    double d = change / z;
    // not a number
    if(!(d < 1e300)) d = 1e300;
    if(d > largest) largest = d;
    }
  res[k] = largest;
  }

KERNEL copy_solution(int n, GLOBAL const double *from, GLOBAL double *to) {
  START
  to[k] = from[k];
  }

// --- starting from the solution of the last frame ---

// mode: 0 = the same, 1 = with the ends exchanged. The numbers in old_ids are undefined in the pixels which were not in any
// region, so we have to check whether they are right. The result is -1 in such pixels.
KERNEL seed_solution(int n, int first, int mode, int sx, GLOBAL const uint *at,
  GLOBAL const int *old_ids, GLOBAL const uint *old_at, int old_n, GLOBAL const double *old, GLOBAL double *hi) {
  START
  int id = first + k, i = old_ids[(size_t) (at[id] >> 16) * sx + (at[id] & 65535)];
  if(i < 0 || i >= old_n || old_at[i] != at[id]) hi[id] = -1;
  else hi[id] = mode ? 1 - old[i] : old[i];
  }

// for the pixels which are still not known (negative): the average of the neighbors which are known
KERNEL extend_solution(int n, int is_y, GLOBAL const int *nei, GLOBAL const double *from, GLOBAL double *to) {
  START
  to[k] = from[k];
  if(from[k] >= 0) return;
  double total = 0;
  int qty = 0;
  for(int d=0; d<4; d++) {
    int i = nei[4*(size_t)k+d];
    double v = -1;
    if(i >= 0) v = from[i];
    else if(is_y) v = i == AT_BOTTOM ? 1 : i == AT_TOP ? 0 : .5;
    if(v >= 0) total += v, qty++;
    }
  if(qty) to[k] = total / qty;
  }

// set the ones which are still not known to 0
KERNEL finish_seed(int n, GLOBAL double *hi) {
  START
  if(hi[k] < 0) hi[k] = 0;
  }

// --- hyperbolic geometry; see mat.cpp and gpu.cpp ---

typedef struct { double m[9]; } mat;

FN mat mat_load(GLOBAL const double *t) { mat r; for(int i=0; i<9; i++) r.m[i] = t[i]; return r; }

FN mat mat_mul(mat a, mat b) {
  mat r;
  for(int u=0; u<3; u++) for(int v=0; v<3; v++)
    r.m[3*u+v] = a.m[3*u] * b.m[v] + a.m[3*u+1] * b.m[3+v] + a.m[3*u+2] * b.m[6+v];
  return r;
  }

// use the periods to move the image of the center as close to the center as possible
FN mat mat_reduce(mat a, int nperiods, GLOBAL const double *periods) {
  for(int iter=0; iter<40; iter++) {
    int found = -1;
    for(int i=0; i<nperiods && found < 0; i++) {
      GLOBAL const double *t = periods + 9*i;
      if(t[6] * a.m[2] + t[7] * a.m[5] + t[8] * a.m[8] < a.m[8] - 1e-9) found = i;
      }
    if(found < 0) break;
    a = mat_mul(mat_load(periods + 9*found), a);
    }
  return a;
  }

// Make sure that this is still an isometry. This is important: other errors would grow exponentially while we are
// moving away, while a tiny error in the isometry is the same for all the points reached from there.
FN mat mat_fix(mat a) {
  for(int c=2; c>=0; c--) {
    double sig = c == 2 ? -1 : 1;
    for(int d=2; d>c; d--) {
      double p = a.m[c] * a.m[d] + a.m[3+c] * a.m[3+d] - a.m[6+c] * a.m[6+d];
      if(d == 2) p = -p;
      for(int i=0; i<9; i+=3) a.m[i+c] -= p * a.m[i+d];
      }
    double q = 1 / sqrt(sig * (a.m[c] * a.m[c] + a.m[3+c] * a.m[3+c] - a.m[6+c] * a.m[6+c]));
    for(int i=0; i<9; i+=3) a.m[i+c] *= q;
    }
  return a;
  }

FN mat mat_ypush(double a) {
  mat r;
  r.m[0] = 1; r.m[1] = r.m[2] = r.m[3] = r.m[6] = 0;
  r.m[4] = r.m[8] = cosh(a); r.m[5] = r.m[7] = sinh(a);
  return r;
  }

FN mat mat_xpush(double a) {
  mat r;
  r.m[4] = 1; r.m[1] = r.m[3] = r.m[5] = r.m[7] = 0;
  r.m[0] = r.m[8] = cosh(a); r.m[2] = r.m[6] = sinh(a);
  return r;
  }

// ypush(-y) * xpush(e) * ypush(y), where ch = cosh(y) and sh = sinh(y). This is accurate even if y is large.
FN mat mat_shifted_xpush(double e, double ch, double sh) {
  double s = sinh(e), h = sinh(e/2), hc = h * ch, hs = h * sh;
  mat r;
  r.m[0] = 1 + 2*h*h; r.m[1] = s * sh;       r.m[2] = s * ch;
  r.m[3] = -s * sh;   r.m[4] = 1 - 2*hs*hs;  r.m[5] = -2*hc*hs;
  r.m[6] = s * ch;    r.m[7] = 2*hc*hs;      r.m[8] = 1 + 2*hc*hc;
  return r;
  }

#define STEP_LENGTH 2.772588722239781237668928485832706  // log(16)
#define MAX_STEPS 24

// M * xpush(e) * ypush(y), up to periods, |e| <= 1/2
//
// To keep all of this accurate, we go to the distance y in steps of length log(16); an error made at some
// point is multiplied by 16 in every following step. Before the j-th step, the points reachable from the
// current one are in the distance at most 16^-j/2 in the x coordinate, and we choose one of 17 evenly spaced
// directions. So, close pixels go the same way for as long as possible, and all these errors are the same for
// them. 'steps' contains the matrices of all the possible steps, for both signs of y.
FN mat locate(mat M, dd e, double y, int nperiods, GLOBAL const double *periods, GLOBAL const double *steps) {
  int sign = y < 0;
  double t = fabs(y), power = 1;
  if(!(t < MAX_STEPS * STEP_LENGTH)) t = MAX_STEPS * STEP_LENGTH;
  for(int j=0; j<MAX_STEPS && t >= STEP_LENGTH; j++) {
    power *= 16;
    double dir = rint(e.hi * power);
    e = dd_add(e, make_dd(-dir / power, 0));
    int id = (int) dir + 8;
    if(id < 0) id = 0;
    if(id > 16) id = 16;
    M = mat_fix(mat_reduce(mat_mul(M, mat_load(steps + 9 * (17 * (MAX_STEPS * sign + j) + id))), nperiods, periods));
    t -= STEP_LENGTH;
    }
  double ch = (power + 1/power) / 2, sh = (power - 1/power) / 2;
  if(sign) sh = -sh, t = -t;
  M = mat_mul(M, mat_mul(mat_shifted_xpush(e.hi, ch, sh), mat_ypush(t)));
  return mat_reduce(M, nperiods, periods);
  }

// For every candidate matrix, the sum of the distances d between the given points and their previous locations;
// or more precisely, of cosh(d/2)-1, but at most 1.
// points: x and y in band coordinates, and the previous location in Minkowski coordinates
// Every sum is divided between the given number of consecutive threads.
KERNEL align_images(int n, int threads, GLOBAL const double *candidates, int npoints, GLOBAL const double *points,
  int nperiods, GLOBAL const double *periods, GLOBAL const double *steps, GLOBAL double *res) {
  START
  double total = 0;
  mat C = mat_load(candidates + 9*(k/threads));
  for(int i=k%threads; i<npoints; i+=threads) {
    GLOBAL const double *p = points + 5*i;
    double x = p[0], ix = rint(x);
    mat M = C;
    double rest = ix;
    while(fabs(rest) > 5) {
      double s = rest > 0 ? 5 : -5;
      M = mat_fix(mat_reduce(mat_mul(M, mat_xpush(s)), nperiods, periods));
      rest -= s;
      }
    M = mat_mul(M, mat_xpush(rest));
    M = locate(M, make_dd(x - ix, 0), p[1], nperiods, periods, steps);
    double dist = sqrt((M.m[8] * p[4] - M.m[2] * p[2] - M.m[5] * p[3] + 1) / 2) - 1;
    total += dist < 1 ? dist : 1;
    }
  res[k] = total;
  }

// the matrix of the given point; the matrices for integer X are given in xmats, starting with xmin
FN mat locate_point(dd x, double y, double xcenter, double xscale, int xmin, int xcount, GLOBAL const double *xmats,
  int nperiods, GLOBAL const double *periods, GLOBAL const double *steps) {
  dd u = dd_mul(dd_sub(x, make_dd(xcenter, 0)), xscale);
  double ix = rint(u.hi);
  int xi = (int) ix - xmin;
  if(xi < 0) xi = 0;
  if(xi >= xcount) xi = xcount-1;
  return locate(mat_load(xmats + 9*xi), dd_add(u, make_dd(-ix, 0)), y, nperiods, periods, steps);
  }

// the distance from the closer boundary, but positive
FN double safe_distance(double hi, double lo, int over) {
  double z = boundary_distance(hi, lo, over);
  return z > 1e-30 ? z : 1e-30;
  }

FN double band_y(double z, int over) {
  double y = log(tan(z * 1.57079632679489661923));
  return over ? y : -y;
  }

// --- soft cuts ---
// A region can consist of parts which are moved in different ways. There is a passage between adjacent parts,
// and the images on its two sides are blended there, by going from one location to the other one.
// For every part p, seams[seam_first[p]] .. seams[seam_first[p+1]-1] describe its passages, as seen from it:
// 0-2: the coordinates of the center of the passage (X as two numbers; the band coordinate y)
// 3-5: the line through the center, across the passage: the product with it is sinh(distance), positive in this part
// 6-14, 15-23: the image of the frame at the center, for this part and for the other one
#define SEAM 24
#define SEAM_WIDTH 1.5

// The point (x,y), as seen from the center of the passage. This is ypush(-a) * xpush(dx) * ypush(y) * center, where a is
// the coordinate of the center.
FN void seen_from_seam(GLOBAL const double *seam, dd x, double y, double xscale, double *v) {
  double dx = dd_sub(x, make_dd(seam[0], seam[1])).hi * xscale, a = seam[2];
  double h = sinh(dx/2), vz = cosh(y);
  h = 2 * h * h * vz;
  v[0] = sinh(dx) * vz;
  v[1] = sinh(y - a) - h * sinh(a);
  v[2] = cosh(y - a) + h * cosh(a);
  }

FN double seam_distance(GLOBAL const double *seam, const double *v) {
  return asinh(v[0] * seam[3] + v[1] * seam[4] + v[2] * seam[5]);
  }

// the passage which the given point is in, or -1
FN int find_seam(int part, dd x, double y, double xscale, GLOBAL const int *seam_first, GLOBAL const double *seams) {
  int best = -1;
  double best_distance = SEAM_WIDTH, v[3];
  for(int i=seam_first[part]; i<seam_first[part+1]; i++) {
    seen_from_seam(seams + SEAM*i, x, y, xscale, v);
    double d = fabs(seam_distance(seams + SEAM*i, v));
    if(d < best_distance) best_distance = d, best = i;
    }
  return best;
  }

// the image of the point (x,y) in the given passage
FN void blended_point(GLOBAL const double *seam, dd x, double y, double xscale, double *res) {
  double v[3];
  seen_from_seam(seam, x, y, xscale, v);
  double here[3], there[3];
  for(int i=0; i<3; i++) {
    here[i] = there[i] = 0;
    for(int j=0; j<3; j++) here[i] += seam[6+3*i+j] * v[j], there[i] += seam[15+3*i+j] * v[j];
    }
  // the two locations are less similar far from the center of the passage; the tiles are small there, so it is better to
  // switch quickly than to stretch them
  double cd = here[2] * there[2] - here[0] * there[0] - here[1] * there[1], width = SEAM_WIDTH;
  double d = cd > 1 ? acosh(cd) : 0;
  if(d > .4) width *= d < .9 ? (.95 - d) / .55 : .05 / .55;
  double t = seam_distance(seam, v) / (2 * width) + .5;
  if(!(t > 0)) t = 0;
  if(t > 1) t = 1;
  t = t * t * t * (10 + t * (6 * t - 15));
  for(int i=0; i<3; i++) res[i] = t * here[i] + (1-t) * there[i];
  double norm = 1 / sqrt(res[2] * res[2] - res[0] * res[0] - res[1] * res[1]);
  for(int i=0; i<3; i++) res[i] *= norm;
  }

// For the given points: the matrices of the frames there, 9 numbers each. The third column is the location.
// If blend is 0, passages are ignored. parts[k] is the part which moves the k-th point.
KERNEL place_points(int n, GLOBAL const int *index, GLOBAL const int *parts, int blend,
  GLOBAL const int *seam_first, GLOBAL const double *seams,
  GLOBAL const double *xhi, GLOBAL const double *xlo, GLOBAL const double *yhi, GLOBAL const double *ylo,
  double xcenter, double xscale, int xmin, int xcount, GLOBAL const double *xmats,
  int nperiods, GLOBAL const double *periods, GLOBAL const double *steps, GLOBAL double *res) {
  START
  int id = index[k], over = yhi[id] > .5;
  dd x = make_dd(xhi[id], xlo[id]);
  double y = band_y(safe_distance(yhi[id], ylo[id], over), over);
  mat M = locate_point(x, y, xcenter, xscale, xmin, xcount, xmats + 9 * (size_t) xcount * parts[k], nperiods, periods, steps);
  int seam = blend ? find_seam(parts[k], x, y, xscale, seam_first, seams) : -1;
  if(seam >= 0) {
    double p[3];
    blended_point(seams + SEAM*seam, x, y, xscale, p);
    for(int i=0; i<3; i++) M.m[3*i+2] = p[i];
    M = mat_reduce(M, nperiods, periods);
    }
  for(int i=0; i<9; i++) res[9*k+i] = M.m[i];
  }

// Draw the points first .. first+n-1, using 4x4 samples for each. The samples are close to each other, so we need the
// higher precision only once.
KERNEL draw_map(int n, int first, GLOBAL const int *nei, GLOBAL const uint *at, int sx, GLOBAL const int *part_of,
  GLOBAL const int *seam_first, GLOBAL const double *seams,
  GLOBAL const double *xhi, GLOBAL const double *xlo, GLOBAL const double *yhi, GLOBAL const double *ylo,
  double xcenter, double xscale, int xmin, int xcount, GLOBAL const double *xmats,
  int nperiods, GLOBAL const double *periods, GLOBAL const double *steps,
  GLOBAL const uint *image, int width, int height, double limit, GLOBAL uint *out) {
  START
  int id = first + k;
  // too deep to be known precisely, and too small to be visible; leave the original color
  if(!(boundary_distance(yhi[id], ylo[id], yhi[id] > .5) > limit)) return;
  int c[4];
  c[0] = id; c[1] = nei[4*(size_t)id]; c[2] = nei[4*(size_t)id+3]; c[3] = -1;
  if(c[1] >= 0) c[3] = nei[4*(size_t)c[1]+3];
  if(c[3] < 0 && c[2] >= 0) c[3] = nei[4*(size_t)c[2]];
  // there is nothing to interpolate with at the boundary
  if(c[1] < 0) c[1] = id;
  if(c[2] < 0) c[2] = id;
  if(c[3] < 0) c[3] = c[1] != id ? c[1] : c[2];

  dd x0 = make_dd(xhi[id], xlo[id]);
  int over = yhi[id] > .5;
  double z0 = safe_distance(yhi[id], ylo[id], over), y = band_y(z0, over);
  int part = part_of[id], seam = find_seam(part, x0, y, xscale, seam_first, seams);
  mat M;
  if(seam < 0) M = locate_point(x0, y, xcenter, xscale, xmin, xcount, xmats + 9 * (size_t) xcount * part, nperiods, periods, steps);
  else {
    // the columns are: how the location changes when we go right and down, and the location
    double p[3], q[3];
    blended_point(seams + SEAM*seam, x0, y, xscale, p);
    for(int j=0; j<3; j++) M.m[3*j+2] = p[j];
    for(int i=0; i<2; i++) {
      int c1 = c[i+1], over1 = yhi[c1] > .5;
      blended_point(seams + SEAM*seam, make_dd(xhi[c1], xlo[c1]), band_y(safe_distance(yhi[c1], ylo[c1], over1), over1), xscale, q);
      for(int j=0; j<3; j++) M.m[3*j+i] = q[j] - p[j];
      }
    M = mat_reduce(M, nperiods, periods);
    }

  float F[9];
  for(int i=0; i<9; i++) F[i] = M.m[i];
  float dx[4], dz[4];
  for(int i=0; i<4; i++) {
    // these are differences between adjacent points, so crossing the cut of a ring is easy to notice
    double d = dd_sub(make_dd(xhi[c[i]], xlo[c[i]]), x0).hi;
    d -= rint(d);
    dx[i] = d * xscale;
    dz[i] = boundary_distance(yhi[c[i]], ylo[c[i]], over) / z0 - 1;
    }
  float ch = cosh(y), sh = sinh(y);
  float half_pi_z = z0 * 1.57079632679489661923, tan0 = tan(z0 * 1.57079632679489661923);

  float total[4];
  for(int p=0; p<4; p++) total[p] = 0;

  for(int b=0; b<4; b++) for(int a=0; a<4; a++) {
    float fx = a * .25f, fy = b * .25f;
    float w1 = fx * (1-fy), w2 = (1-fx) * fy, w3 = fx * fy;
    float e = w1 * dx[1] + w2 * dx[2] + w3 * dx[3];
    float ratio = 1 + w1 * dz[1] + w2 * dz[2] + w3 * dz[3];
    float dy = log(tan(half_pi_z * ratio) / tan0);
    if(!over) dy = -dy;
    // mat_shifted_xpush(e, ch, sh) * ypush(dy) * center
    float s = sinh(e), h = sinh(e/2), hc = h * ch, hs = h * sh;
    float vy = sinh(dy), vz = cosh(dy);
    float q0 = s * sh * vy + s * ch * vz;
    float q1 = (1 - 2*hs*hs) * vy - 2*hc*hs * vz;
    float q2 = 2*hc*hs * vy + (1 + 2*hc*hc) * vz;
    if(seam >= 0) q0 = fx, q1 = fy, q2 = 1;
    float p0 = F[0]*q0 + F[1]*q1 + F[2]*q2;
    float p1 = F[3]*q0 + F[4]*q1 + F[5]*q2;
    float p2 = F[6]*q0 + F[7]*q1 + F[8]*q2;
    // interpolate between the pixels of the image, so that it can be magnified
    float px = (1 + p0 / (1+p2)) * height * .5f - .5f;
    float py = (1 + p1 / (1+p2)) * height * .5f - .5f;
    if(!(px > 0)) px = 0;
    if(!(py > 0)) py = 0;
    int ix = px, iy = py;
    if(ix > width-2) ix = width-2;
    if(iy > height-2) iy = height-2;
    float ax = px - ix, ay = py - iy;
    if(ax > 1) ax = 1;
    if(ay > 1) ay = 1;
    GLOBAL const uint *im = image + (size_t) iy * width + ix;
    uint c00 = im[0], c10 = im[1], c01 = im[width], c11 = im[width+1];
    for(int p=0; p<4; p++) {
      int sh = 8*p;
      float top = ((c00 >> sh) & 255) * (1-ax) + ((c10 >> sh) & 255) * ax;
      float bottom = ((c01 >> sh) & 255) * (1-ax) + ((c11 >> sh) & 255) * ax;
      total[p] += top * (1-ay) + bottom * ay;
      }
    }

  uint res = 0;
  for(int p=0; p<4; p++) res |= ((uint) (total[p] / 16 + .5f)) << (8*p);
  out[(size_t) (at[id] >> 16) * sx + (at[id] & 65535)] = res;
  }
)KERNELS"
