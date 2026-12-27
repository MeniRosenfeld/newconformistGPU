// The code executed on the GPU. This is included in gpu.cpp as a string, and compiled when the
// program is run, as either OpenCL C or CUDA C++; the macros below hide the differences.
// Every kernel is executed for k = 0..n-1, where n is its first parameter.
R"KERNELS(
#ifdef USE_CUDA
#define KERNEL extern "C" __global__ void
#define FN __device__ static inline
#define GLOBAL
#define START int k = blockIdx.x * blockDim.x + threadIdx.x; if(k >= n) return;
typedef unsigned int uint;
#else
#pragma OPENCL EXTENSION cl_khr_fp64 : enable
#define KERNEL __kernel void
#define FN static inline
#define GLOBAL __global
#define START int k = get_global_id(0); if(k >= n) return;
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

// --- multigrid; see multigrid.cpp ---
// weight is ignored in the finest grid, where W = 4 and any of the neighbors may be missing

FN float mg_residual(int k, int W, int finest, GLOBAL const int *nei, GLOBAL const float *weight, 
  GLOBAL const float *extra, GLOBAL const float *x, GLOBAL const float *b) {
  float xk = x[k], s = b[k] - extra[k] * xk;
  size_t at = (size_t) k * W;
  if(finest) {
    for(int j=0; j<4; j++) { int k2 = nei[at+j]; if(k2 >= 0) s += x[k2] - xk; }
    }
  else 
    for(int j=0; j<W; j++) { int k2 = nei[at+j]; if(k2 < 0) break; s += weight[at+j] * (x[k2] - xk); }
  return s;
  }

KERNEL residual(int n, int W, int finest, GLOBAL const int *nei, GLOBAL const float *weight, 
  GLOBAL const float *extra, GLOBAL const float *x, GLOBAL const float *b, GLOBAL float *r) {
  START
  r[k] = mg_residual(k, W, finest, nei, weight, extra, x, b);
  }

KERNEL smooth_first(int n, GLOBAL const float *inv, GLOBAL const float *b, GLOBAL float *d, GLOBAL float *x, float ra) {
  START
  x[k] = d[k] = ra * b[k] * inv[k];
  }

KERNEL smooth(int n, int W, int finest, GLOBAL const int *nei, GLOBAL const float *weight, 
  GLOBAL const float *extra, GLOBAL const float *inv, GLOBAL const float *x, GLOBAL const float *b,
  GLOBAL float *d, GLOBAL float *xout, float da, float ra) {
  START
  float r = mg_residual(k, W, finest, nei, weight, extra, x, b);
  float dk = ra * r * inv[k];
  if(da != 0) dk += da * d[k];
  d[k] = dk;
  xout[k] = x[k] + dk;
  }

KERNEL restrict_to(int n, GLOBAL const int *child_start, GLOBAL const int *child, GLOBAL const float *r, GLOBAL float *b) {
  START
  float s = 0;
  for(int i=child_start[k]; i<child_start[k+1]; i++) s += r[child[i]];
  b[k] = s;
  }

KERNEL prolong_from(int n, GLOBAL const int *parent, GLOBAL const float *coarse, GLOBAL float *x) {
  START
  x[k] += coarse[parent[k]];
  }

// --- conjugate gradients ---

KERNEL cg_rhs(int n, GLOBAL const double *r, GLOBAL float *b, double scale) {
  START
  b[k] = r[k] * scale;
  }

KERNEL cg_direction(int n, GLOBAL const float *z, GLOBAL double *p, double beta) {
  START
  p[k] = beta == 0 ? z[k] : z[k] + beta * p[k];
  }

KERNEL cg_apply(int n, GLOBAL const int *nei, GLOBAL const float *diag, GLOBAL const double *p, GLOBAL double *q) {
  START
  double s = diag[k] * p[k];
  for(int j=0; j<4; j++) { int k2 = nei[4*(size_t)k+j]; if(k2 >= 0) s -= p[k2]; }
  q[k] = s;
  }

KERNEL cg_step(int n, double alpha, GLOBAL const double *p, GLOBAL const double *q, GLOBAL double *x, GLOBAL double *r) {
  START
  x[k] += alpha * p[k];
  r[k] -= alpha * q[k];
  }

KERNEL clear(int n, GLOBAL double *x) {
  START
  x[k] = 0;
  }

// n partial sums of N products
KERNEL dot_product(int n, int N, GLOBAL const double *a, GLOBAL const double *b, GLOBAL double *res) {
  START
  double s = 0;
  for(int i=k; i<N; i+=n) s += a[i] * b[i];
  res[k] = s;
  }

KERNEL dot_product_float(int n, int N, GLOBAL const double *a, GLOBAL const float *b, GLOBAL double *res) {
  START
  double s = 0;
  for(int i=k; i<N; i+=n) s += a[i] * b[i];
  res[k] = s;
  }

KERNEL partial_sum(int n, int N, GLOBAL const double *a, GLOBAL double *res) {
  START
  double s = 0;
  for(int i=k; i<N; i+=n) s += a[i];
  res[k] = s;
  }

KERNEL partial_max(int n, int N, GLOBAL const double *a, GLOBAL double *res) {
  START
  double s = 0;
  for(int i=k; i<N; i+=n) s = fmax(s, fabs(a[i]));
  res[k] = s;
  }

// the residual of the solution hi+lo
KERNEL exact_residual(int n, GLOBAL const int *nei, GLOBAL const float *diag, GLOBAL const double *rhs, 
  GLOBAL const double *hi, GLOBAL const double *lo, GLOBAL double *r) {
  START
  dd xk = make_dd(hi[k], lo[k]), s = make_dd(rhs[k], 0);
  double others = diag[k];
  for(int j=0; j<4; j++) {
    int k2 = nei[4*(size_t)k+j];
    if(k2 < 0) continue;
    s = dd_add(s, dd_sub(make_dd(hi[k2], lo[k2]), xk));
    others -= 1;
    }
  if(others != 0) s = dd_sub(s, dd_mul(xk, others));
  r[k] = s.hi;
  }

KERNEL add_correction(int n, GLOBAL const double *dx, GLOBAL double *hi, GLOBAL double *lo) {
  START
  dd s = dd_add(make_dd(hi[k], lo[k]), make_dd(dx[k], 0));
  hi[k] = s.hi; lo[k] = s.lo;
  }

KERNEL gather(int n, GLOBAL const int *index, GLOBAL const double *hi, GLOBAL const double *lo, GLOBAL double *res) {
  START
  res[2*k] = hi[index[k]]; res[2*k+1] = lo[index[k]];
  }

// --- the map ---

// distance of Y from the closer boundary
FN double boundary_distance(double hi, double lo, int over) {
  if(!over) return hi + lo;
  dd r = dd_sub(make_dd(1, 0), make_dd(hi, lo));
  return r.hi + r.lo;
  }

// For the points chunk[k] .. chunk[k+1]-1: the sums of squared differences of X and Y, which tell us how
// X should be scaled, and the smallest distance of Y from the boundary. Points close to the boundary, and to
// the ends of the band (unless this is a ring), are less accurate, so they have smaller weights.
KERNEL measure_map(int n, GLOBAL const int *chunk, GLOBAL const int *nei, 
  GLOBAL const double *xhi, GLOBAL const double *xlo, GLOBAL const double *yhi, GLOBAL const double *ylo, GLOBAL double *res) {
  START
  double sx = 0, sy = 0, closest = 1;
  for(int i=chunk[k]; i<chunk[k+1]; i++) {
    double x = xhi[i], y = yhi[i];
    closest = fmin(closest, boundary_distance(y, ylo[i], y > .5));
    int right = nei[4*(size_t)i], down = nei[4*(size_t)i+3];
    if(right < 0 || down < 0) continue;
    double w = y * (1-y) * x * (1-x);
    if(w <= 0) continue;
    double x1 = xhi[right] - x, x2 = xhi[down] - x, y1 = yhi[right] - y, y2 = yhi[down] - y;
    sx += w * (x1*x1 + x2*x2);
    sy += w * (y1*y1 + y2*y2);
    }
  res[3*k] = sx; res[3*k+1] = sy; res[3*k+2] = closest;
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
KERNEL align_images(int n, GLOBAL const double *candidates, int npoints, GLOBAL const double *points, 
  int nperiods, GLOBAL const double *periods, GLOBAL const double *steps, GLOBAL double *res) {
  START
  double total = 0;
  mat C = mat_load(candidates + 9*k);
  for(int i=0; i<npoints; i++) {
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

// the locations of the given points, in Minkowski coordinates
KERNEL place_points(int n, GLOBAL const int *index, 
  GLOBAL const double *xhi, GLOBAL const double *xlo, GLOBAL const double *yhi, GLOBAL const double *ylo,
  double xcenter, double xscale, int xmin, int xcount, GLOBAL const double *xmats,
  int nperiods, GLOBAL const double *periods, GLOBAL const double *steps, GLOBAL double *res) {
  START
  int id = index[k], over = yhi[id] > .5;
  double y = band_y(safe_distance(yhi[id], ylo[id], over), over);
  mat M = locate_point(make_dd(xhi[id], xlo[id]), y, xcenter, xscale, xmin, xcount, xmats, nperiods, periods, steps);
  for(int i=0; i<3; i++) res[3*k+i] = M.m[3*i+2];
  }

// Draw the points first .. first+n-1, using 4x4 samples for each. The samples are close to each other, so we need the higher precision only once.
KERNEL draw_map(int n, int first, GLOBAL const int *nei, GLOBAL const int *position,
  GLOBAL const double *xhi, GLOBAL const double *xlo, GLOBAL const double *yhi, GLOBAL const double *ylo,
  double xcenter, double xscale, int xmin, int xcount, GLOBAL const double *xmats,
  int nperiods, GLOBAL const double *periods, GLOBAL const double *steps, 
  GLOBAL const uint *image, int width, int height, GLOBAL uint *out) {
  START
  int id = first + k;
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
  mat M = locate_point(x0, y, xcenter, xscale, xmin, xcount, xmats, nperiods, periods, steps);
  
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
    size_t at = (size_t) iy * width + ix;
    uint c00 = image[at], c10 = image[at+1], c01 = image[at+width], c11 = image[at+width+1];
    for(int p=0; p<4; p++) {
      int sh = 8*p;
      float top = ((c00 >> sh) & 255) * (1-ax) + ((c10 >> sh) & 255) * ax;
      float bottom = ((c01 >> sh) & 255) * (1-ax) + ((c11 >> sh) & 255) * ax;
      total[p] += top * (1-ay) + bottom * ay;
      }
    }
  
  uint res = 0;
  for(int p=0; p<4; p++) res |= ((uint) (total[p] / 16 + .5f)) << (8*p);
  out[position[id]] = res;
  }
)KERNELS"
