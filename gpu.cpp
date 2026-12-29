// using the GPU, via OpenCL (CAP_OPENCL) or CUDA (CAP_CUDA)
// (not a part of the original newconformist; see CHANGES.md)
//
// multigrid_solver is the GPU version of multigrid.cpp, and 'backend' makes it available as '-solver gpu'. The Bad Apple
// maker uses 'renderer' instead, which computes all the regions of a frame together, and also draws them. The code
// executed on the GPU is in gpu_kernels.cpp.

#include <deque>

#if CAP_OPENCL
#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>
#elif CAP_CUDA
#include <cuda.h>
#include <nvrtc.h>
#endif

namespace nconf {

namespace gpu {

const char *kernel_source =
#include "gpu_kernels.cpp"
;

int device_id = 0;

// --- the parts which are different in OpenCL and CUDA ---

#if CAP_OPENCL

typedef cl_mem handle;
typedef cl_kernel kernel;

cl_context context;
cl_command_queue queue;
cl_program program;

void check(cl_int err, const string& what) {
  if(err != CL_SUCCESS) die("OpenCL error " + std::to_string(err) + " in " + what);
  }

void init_device() {
  cl_uint qty = 0;
  clGetPlatformIDs(0, nullptr, &qty);
  vector<cl_platform_id> platforms(qty);
  if(qty) check(clGetPlatformIDs(qty, platforms.data(), nullptr), "clGetPlatformIDs");

  // GPUs go first
  vector<cl_device_id> devices;
  for(cl_device_type type: { CL_DEVICE_TYPE_GPU, CL_DEVICE_TYPE_ACCELERATOR, CL_DEVICE_TYPE_CPU }) for(auto p: platforms) {
    cl_uint dq = 0;
    if(clGetDeviceIDs(p, type, 0, nullptr, &dq) != CL_SUCCESS || !dq) continue;
    auto at = devices.size();
    devices.resize(at + dq);
    check(clGetDeviceIDs(p, type, dq, &devices[at], nullptr), "clGetDeviceIDs");
    }
  if(devices.empty()) die("no OpenCL devices found");
  if(device_id < 0 || device_id >= isize(devices)) die("there are only " + std::to_string(devices.size()) + " OpenCL devices");
  auto device = devices[device_id];

  char name[256] = "";
  clGetDeviceInfo(device, CL_DEVICE_NAME, sizeof(name), name, nullptr);
  printf("OpenCL device: %s\n", name);
  cl_device_fp_config fp = 0;
  clGetDeviceInfo(device, CL_DEVICE_DOUBLE_FP_CONFIG, sizeof(fp), &fp, nullptr);
  if(!fp) die("this device does not support double precision");

  cl_int err;
  context = clCreateContext(nullptr, 1, &device, nullptr, nullptr, &err); check(err, "clCreateContext");
  queue = clCreateCommandQueue(context, device, 0, &err); check(err, "clCreateCommandQueue");
  program = clCreateProgramWithSource(context, 1, &kernel_source, nullptr, &err); check(err, "clCreateProgramWithSource");
  if(clBuildProgram(program, 1, &device, "-cl-std=CL1.2", nullptr, nullptr) != CL_SUCCESS) {
    size_t len = 0;
    clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &len);
    string log(len, ' ');
    clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, len, &log[0], nullptr);
    die("cannot compile the GPU code:\n" + log);
    }
  }

kernel find_kernel(const string& name) {
  cl_int err;
  auto res = clCreateKernel(program, name.c_str(), &err);
  check(err, "clCreateKernel " + name);
  return res;
  }

handle allocate(size_t bytes) {
  cl_int err;
  auto res = clCreateBuffer(context, CL_MEM_READ_WRITE, bytes, nullptr, &err);
  check(err, "clCreateBuffer of size " + std::to_string(bytes));
  return res;
  }

void release(handle h) { clReleaseMemObject(h); }

void write(handle h, const void *data, size_t bytes) {
  check(clEnqueueWriteBuffer(queue, h, CL_TRUE, 0, bytes, data, 0, nullptr, nullptr), "clEnqueueWriteBuffer");
  }

void read(handle h, void *data, size_t bytes) {
  check(clEnqueueReadBuffer(queue, h, CL_TRUE, 0, bytes, data, 0, nullptr, nullptr), "clEnqueueReadBuffer");
  }

void finish() { check(clFinish(queue), "clFinish"); }

void launch(kernel k, const char *name, int n, const vector<pair<const void*, size_t>>& args) {
  for(int i=0; i<isize(args); i++)
    check(clSetKernelArg(k, i, args[i].second, args[i].first), string("clSetKernelArg ") + std::to_string(i) + " of " + name);
  size_t local = 64, global = (n + local - 1) / local * local;
  check(clEnqueueNDRangeKernel(queue, k, 1, nullptr, &global, &local, 0, nullptr, nullptr), name);
  }

#elif CAP_CUDA

typedef CUdeviceptr handle;
typedef CUfunction kernel;

CUcontext context;
CUmodule module;

void check(CUresult err, const string& what) {
  if(err == CUDA_SUCCESS) return;
  const char *s = nullptr;
  cuGetErrorString(err, &s);
  die("CUDA error " + std::to_string(int(err)) + " in " + what + ": " + (s ? s : "?"));
  }

void init_device() {
  check(cuInit(0), "cuInit");
  CUdevice device;
  check(cuDeviceGet(&device, device_id), "cuDeviceGet");
  char name[256] = "";
  cuDeviceGetName(name, sizeof(name), device);
  printf("CUDA device: %s\n", name);
  check(cuDevicePrimaryCtxRetain(&context, device), "cuDevicePrimaryCtxRetain");
  check(cuCtxSetCurrent(context), "cuCtxSetCurrent");

  nvrtcProgram prog;
  if(nvrtcCreateProgram(&prog, kernel_source, "gpu_kernels.cpp", 0, nullptr, nullptr) != NVRTC_SUCCESS) die("nvrtcCreateProgram failed");
  const char *options[] = { "-DUSE_CUDA", "--std=c++14" };
  if(nvrtcCompileProgram(prog, 2, options) != NVRTC_SUCCESS) {
    size_t len = 0;
    nvrtcGetProgramLogSize(prog, &len);
    string log(len, ' ');
    nvrtcGetProgramLog(prog, &log[0]);
    die("cannot compile the GPU code:\n" + log);
    }
  size_t len = 0;
  nvrtcGetPTXSize(prog, &len);
  string ptx(len, ' ');
  nvrtcGetPTX(prog, &ptx[0]);
  nvrtcDestroyProgram(&prog);
  check(cuModuleLoadData(&module, ptx.c_str()), "cuModuleLoadData");
  }

kernel find_kernel(const string& name) {
  kernel res;
  check(cuModuleGetFunction(&res, module, name.c_str()), "cuModuleGetFunction " + name);
  return res;
  }

handle allocate(size_t bytes) {
  handle res;
  check(cuMemAlloc(&res, bytes), "cuMemAlloc of size " + std::to_string(bytes));
  return res;
  }

void release(handle h) { cuMemFree(h); }

void write(handle h, const void *data, size_t bytes) { check(cuMemcpyHtoD(h, data, bytes), "cuMemcpyHtoD"); }
void read(handle h, void *data, size_t bytes) { check(cuMemcpyDtoH(data, h, bytes), "cuMemcpyDtoH"); }

void finish() { check(cuCtxSynchronize(), "cuCtxSynchronize"); }

void launch(kernel k, const char *name, int n, const vector<pair<const void*, size_t>>& args) {
  vector<void*> params;
  for(auto& a: args) params.push_back((void*) a.first);
  int local = 64;
  check(cuLaunchKernel(k, (n + local - 1) / local, 1, 1, local, 1, 1, 0, nullptr, params.data(), nullptr), name);
  }

#endif

// --- common ---

// the time taken by every kernel; measuring it makes everything slower
bool profile = false;
struct profile_data { ld time = 0, longest = 0; long long qty = 0; };
std::map<string, profile_data> profiled;

template<class T> void profiling(const string& name, const T& action) {
  if(!profile) { action(); return; }
  auto start = std::chrono::steady_clock::now();
  action();
  finish();
  auto& p = profiled[name];
  ld time = std::chrono::duration<ld>(std::chrono::steady_clock::now() - start).count();
  p.time += time; p.longest = max(p.longest, time);
  p.qty++;
  }

void print_profile() {
  vector<pair<ld, string>> v;
  ld total = 0;
  for(auto& p: profiled) v.emplace_back(-p.second.time, p.first), total += p.second.time;
  sort(v.begin(), v.end());
  printf("GPU profile: %.3Lf s in total\n", total);
  for(auto& p: v) {
    auto& d = profiled[p.second];
    printf("  %8.3Lf s %5.1Lf%% %8lld times %9.4Lf ms each, longest %9.3Lf ms: %s\n",
      d.time, 100 * d.time / total, d.qty, 1000 * d.time / d.qty, 1000 * d.longest, p.second.c_str());
    }
  }

// this has to be called before anything else is done
void init() {
  static bool initialized = false;
  if(initialized) return;
  initialized = true;
  init_device();
  if(profile) atexit(print_profile);
  }

// an array in the memory of the GPU; the memory is reused when the size changes
struct buffer {
  handle h;
  size_t capacity = 0;
  buffer() {}
  buffer(const buffer&) = delete;
  void operator = (const buffer&) = delete;
  ~buffer() { if(capacity) release(h); }

  void need(size_t bytes) {
    // zero-sized buffers are not allowed
    if(!bytes) bytes = 8;
    if(bytes <= capacity) return;
    if(capacity) release(h);
    capacity = 0;
    h = allocate(bytes);
    capacity = bytes;
    }

  void swap(buffer& b) { std::swap(h, b.h); std::swap(capacity, b.capacity); }

  template<class T> void upload(const T *data, size_t qty) {
    need(qty * sizeof(T));
    if(qty) profiling("copying to the GPU", [&] { write(h, data, qty * sizeof(T)); });
    }
  template<class T> void upload(const vector<T>& v) { upload(v.data(), v.size()); }

  // the vector should already have the right size
  template<class T> void download(T *data, size_t qty) {
    if(qty) profiling("copying from the GPU", [&] { read(h, data, qty * sizeof(T)); });
    }
  template<class T> void download(vector<T>& v) { download(v.data(), v.size()); }
  };

pair<const void*, size_t> argument(const buffer& b) { return {&b.h, sizeof(b.h)}; }
pair<const void*, size_t> argument(const int& i) { return {&i, sizeof(i)}; }
pair<const void*, size_t> argument(const float& i) { return {&i, sizeof(i)}; }
pair<const void*, size_t> argument(const double& i) { return {&i, sizeof(i)}; }

// execute the given kernel for 0..n-1; the types of the arguments have to match exactly
template<class... T> void run(const char *name, int n, const T&... args) {
  static std::map<string, kernel> kernels;
  if(!n) return;
  if(!kernels.count(name)) kernels[name] = find_kernel(name);
  profiling(n < 200000 ? name + string(" (small)") : string(name), [&] {
    launch(kernels[name], name, n, { argument(n), argument(args)... });
    });
  }

// --- solving the equations ---

struct multigrid_solver {

  // see mg_level; 'links' is explained at make_links in gpu_kernels.cpp
  struct level {
    int n, width;
    buffer at, nei, weight, links, extra[2], inv[2], parent, child_start, child;
    // used by 'cycle'; the current solution is x[current]
    buffer x[2], b, d;
    int current;
    };

  std::deque<level> levels;
  int N;                              // the number of the unknowns
  // from this level on, everything is so small that the CPU is faster; it is the first one in mg
  int host_level;
  mg_hierarchy mg;

  // for X and Y: the equations (see stencil_system), and the solution, which is hi+lo
  buffer diag[2], rhs[2], hi[2], lo[2];
  // conjugate gradients; the kernels write to the 'out' ones, which are then swapped with the original ones
  buffer p, pout, q, r, rout, dx, dxout;
  int iterations;
  // sums
  buffer partial, partial2;
  const int parts = 1 << 18, parts2 = 1 << 12;
  // creating the equations and the grids; ids are the numbers of the unknowns in all the pixels
  buffer ids, runs, boundary, root, slots, counts, failed;

  // the solution of the last frame, see keep_solution
  int old_n = 0;
  buffer old_ids, old_at, old[2];

  void set_size(int n) {
    init();
    N = n;
    if(levels.empty()) levels.emplace_back();
    auto& L = levels[0];
    L.n = N; L.width = 4;
    L.weight.need(0);
    L.at.need(N * sizeof(int));
    L.nei.need(4 * N * sizeof(int));
    for(int i: {0, 1}) {
      L.extra[i].need(N * sizeof(float)); diag[i].need(N * sizeof(float)); rhs[i].need(N * sizeof(double));
      hi[i].need(N * sizeof(double)); lo[i].need(N * sizeof(double));
      }
    for(auto b: {&p, &pout, &q, &r, &rout, &dx, &dxout}) b->need(N * sizeof(double));
    }

  // use the given equations
  void prepare(const stencil_system& sys) {
    set_size(size(sys.nei));
    auto& L = levels[0];
    vector<unsigned> at(N);
    vector<float> fdiag(N);
    vector<double> drhs(N);
    for(int k=0; k<N; k++) at[k] = unsigned(sys.points[k].y) * 65536 + sys.points[k].x;
    L.at.upload(at);
    L.nei.upload((const int*) sys.nei.data(), 4 * (size_t) N);
    for(int i: {0, 1}) {
      parallel_for(N, [&] (int from, int to) { for(int k=from; k<to; k++) fdiag[k] = sys.diag[i][k], drhs[k] = sys.rhs[i][k]; });
      diag[i].upload(fdiag); rhs[i].upload(drhs);
      run("finest_extra", N, L.nei, diag[i], L.extra[i]);
      }
    build_grids();
    }

  // The equations for regions of an image, given as runs of pixels and their boundaries; see number_pixels and set_boundary
  // in gpu_kernels.cpp. The regions cannot have any holes.
  void prepare(int n, const vector<int>& run_data, const vector<int>& boundary_data) {
    set_size(n);
    auto& L = levels[0];
    ids.need(SX * (size_t) SY * sizeof(int));
    runs.upload(run_data); boundary.upload(boundary_data);
    run("number_pixels", size(run_data) / 3, runs, SX, ids, L.at);
    run("find_neighbors", N, SX, L.at, ids, L.nei);
    run("set_boundary", size(boundary_data) / 2, boundary, ids, L.nei);
    run("make_equations", N, float(edge_boundary ? 2 : 1), L.nei, diag[0], diag[1], rhs[0], rhs[1], L.extra[0], L.extra[1]);
    build_grids();
    }

  // given the numbers of something in every group, compute the numbers of the first ones; returns the total
  int number_groups(int groups) {
    vector<int> v(groups);
    counts.download(v);
    int total = 0;
    for(int& i: v) { int qty = i; i = total; total += qty; }
    counts.upload(v);
    return total;
    }

  void build_grids() {
    inverse(0);
    for(host_level = 0; host_level == 0 || (levels[host_level].n > 2000 && host_level < 16); host_level++) {
      if(isize(levels) <= host_level + 1) levels.emplace_back();
      coarsen(host_level);
      }
    for(int l=0; l<=host_level; l++) {
      auto& G = levels[l];
      for(auto b: {&G.x[0], &G.x[1], &G.b, &G.d}) b->need(G.n * sizeof(float));
      if(l == host_level) break;
      G.links.need(G.n * sizeof(int));
      run("make_links", G.n, G.width, int(l == 0), G.nei, G.weight, G.extra[0], G.extra[1], G.links);
      }

    // the rest is computed by the CPU
    auto& G = levels[host_level];
    mg.levels.clear();
    mg.levels.emplace_back();
    auto& L = mg.levels[0];
    L.n = G.n; L.width = G.width;
    L.nei.resize(L.n * (size_t) L.width); G.nei.download(L.nei);
    L.weight.resize(L.nei.size()); G.weight.download(L.weight);
    vector<unsigned> at(L.n);
    G.at.download(at);
    for(auto a: at) L.at.emplace_back(a & 65535, a >> 16);
    for(int i: {0, 1}) {
      L.extra[i].resize(L.n); G.extra[i].download(L.extra[i]);
      L.inv[i].resize(L.n); G.inv[i].download(L.inv[i]);
      }
    while(mg.coarsen()) ;
    }

  // the same as mg_hierarchy::init_inverse
  void inverse(int l) {
    auto& L = levels[l];
    for(int i: {0, 1}) {
      L.inv[i].need(L.n * sizeof(float));
      run("inverse_diagonal", L.n, L.width, int(l == 0), L.nei, L.weight, L.extra[i], L.inv[i]);
      }
    }

  // the same as mg_hierarchy::coarsen
  void coarsen(int l) {
    auto &L = levels[l], &C = levels[l+1];
    int finest = l == 0;
    const int group = 256;    // GROUP in gpu_kernels.cpp

    int groups = (L.n + group - 1) / group;
    root.need(L.n * sizeof(int));
    run("coarse_roots", L.n, L.width, finest, L.at, L.nei, root);
    counts.need(groups * sizeof(int));
    run("count_roots", groups, L.n, root, counts);
    C.n = number_groups(groups);
    L.parent.need(L.n * sizeof(int)); C.at.need(C.n * sizeof(int));
    run("number_roots", groups, L.n, root, counts, L.at, L.parent, C.at);
    run("set_parents", L.n, root, L.parent);

    groups = (C.n + group - 1) / group;
    slots.need(C.n * sizeof(int));
    C.child_start.need((C.n + 1) * sizeof(int)); C.child.need(L.n * sizeof(int));
    run("clear_ints", C.n, slots);
    run("count_children", L.n, L.parent, slots);
    run("sum_groups", groups, C.n, slots, counts);
    number_groups(groups);
    run("start_children", groups, C.n, slots, counts, C.child_start);
    run("clear_ints", C.n, slots);
    run("list_children", L.n, L.parent, C.child_start, slots, C.child);
    run("sort_children", C.n, C.child_start, C.child);

    vector<int> flag = {1};
    for(C.width = 8; flag[0]; C.width *= 2) {
      C.nei.need(C.n * (size_t) C.width * sizeof(int)); C.weight.need(C.n * (size_t) C.width * sizeof(float));
      flag[0] = 0; failed.upload(flag);
      run("connect_coarse", C.n, L.width, finest, L.nei, L.weight, L.parent, C.child_start, C.child, C.width, C.nei, C.weight, failed);
      failed.download(flag);
      if(!flag[0]) break;
      }

    for(int i: {0, 1}) C.extra[i].need(C.n * sizeof(float));
    run("coarse_extra", C.n, C.child_start, C.child, L.extra[0], L.extra[1], C.extra[0], C.extra[1]);
    inverse(l+1);
    }

  // run a kernel which needs the equations of a level
  template<class... T> void run_grid(const char *kernel, int n, int l, int i, const T&... args) {
    auto& G = levels[l];
    run(kernel, n, G.width, int(l == 0), G.links, G.nei, G.weight, G.extra[i], G.inv[i], args...);
    }

  // The same as mg_hierarchy::cycle, but the consecutive steps are done together where possible, so that the memory is
  // accessed less. In the finest grid, returns the scalar product of b and the solution.
  double cycle(int l, int i) {
    auto& G = levels[l];
    if(l == host_level) {
      if(isize(mg.temp) < isize(mg.levels)) mg.temp.resize(mg.levels.size());
      auto& w = mg.temp[0];
      w.b.resize(G.n);
      G.b.download(w.b);
      mg.cycle(0, i);
      G.x[0].upload(w.x);
      G.current = 0;
      return 0;
      }

    static_assert(mg_smoothing >= 2, "smooth_start does two steps");
    const float hi = 2, lo = hi / mg_ratio, mid = (hi + lo) / 2, sigma = (hi + lo) / (hi - lo);
    float da[mg_smoothing], ra[mg_smoothing], rho = 1 / sigma;
    da[0] = 0; ra[0] = 1 / mid;
    for(int m=1; m<mg_smoothing; m++) {
      float rho1 = 1 / (2 * sigma - rho);
      da[m] = rho * rho1; ra[m] = 4 * rho1 / (hi - lo); rho = rho1;
      }

    auto smooth = [&] (int m) {
      run_grid("smooth", G.n, l, i, G.b, G.d, G.x[G.current], G.x[!G.current], da[m], ra[m], int(m == mg_smoothing-1));
      G.current = !G.current;
      };

    G.current = 0;
    run_grid("smooth_start", G.n, l, i, G.b, G.d, G.x[0], ra[0], da[1], ra[1]);
    for(int m=2; m<mg_smoothing; m++) smooth(m);

    auto& C = levels[l+1];
    run_grid("restrict_residual", C.n, l, i, G.b, G.x[G.current], C.child_start, C.child, C.b);
    cycle(l+1, i);

    run_grid("smooth_corrected", G.n, l, i, G.b, G.d, G.x[G.current], G.x[!G.current], G.parent, C.x[C.current], ra[0]);
    G.current = !G.current;
    const int last = mg_smoothing-1;
    for(int m=1; m<last; m++) smooth(m);
    if(l) { smooth(last); return 0; }

    double res = total("smooth_last", G.width, 1, G.links, G.nei, G.weight, G.extra[i], G.inv[i],
      G.b, G.d, G.x[G.current], G.x[!G.current], da[last], ra[last]);
    G.current = !G.current;
    return res;
    }

  // The sum of the partial results computed by the given kernel. They are added in two steps, so that the first one can use
  // enough threads, and there is not much to copy after the second one.
  template<class... T> double total(const char *kernel, const T&... args) {
    partial.need(parts * sizeof(double)); partial2.need(parts2 * sizeof(double));
    int m = min(parts, N), m2 = min(parts2, m);
    run(kernel, m, N, args..., partial);
    run("partial_sum", m2, m, partial, partial2);
    vector<double> res(m2);
    partial2.download(res);
    double sum = 0;
    for(double d: res) sum += d;
    return sum;
    }

  // the greatest absolute value
  double largest(const buffer& b) {
    partial.need(parts * sizeof(double));
    vector<double> res(min(parts, N));
    run("partial_max", size(res), N, b, partial);
    partial.download(res);
    double best = 0;
    for(double d: res) if(!(d <= best)) best = d;
    return best;
    }

  // Keep the current solution, to use it as the starting point for the next frame. After that, it is not available anymore.
  void keep_solution() {
    old_n = N;
    old_ids.swap(ids); old_at.swap(levels[0].at);
    for(int i: {0, 1}) old[i].swap(hi[i]);
    }

  // Solve for the right hand side in r, up to the given relative error; the result is in dx. Also stop when enough(),
  // called with the number of iterations done, returns true.
  void approximate(int i, double precision, const std::function<bool(int)>& enough = nullptr) {
    run("clear", N, dx);
    double start = total("dot_product", r, r);
    if(!(start > 0)) return;
    auto& L = levels[0];
    double scale = 1 / sqrt(start), now = start, rz = 0;
    run("cg_rhs", N, r, L.b, scale);
    int iter = 0;
    while(now > start * precision * precision) {
      if(iter == 300) { printf("warning: multigrid does not converge\n"); break; }
      double rz1 = cycle(0, i) / scale;
      double beta = iter ? rz1 / rz : 0; rz = rz1;
      double alpha = rz / total("cg_direction", L.links, L.nei, diag[i], L.x[L.current], p, beta, pout, q);
      p.swap(pout);
      now = total("cg_step", alpha, p, q, dx, r, dxout, rout, L.b, scale);
      dx.swap(dxout); r.swap(rout);
      iter++;
      if(enough && enough(iter)) break;
      }
    iterations += iter;
    }

  // solve for X (i=0) or Y (i=1); the result is hi[i] + lo[i], up to the given absolute error
  void solve(int i, double precision) {
    iterations = 0;
    run("clear", N, hi[i]);
    run("clear", N, lo[i]);
    // more is not possible in one step, because of the precision of double
    double step = 1e-10;
    for(int iter=0; iter<6; iter++) {
      run("exact_residual", N, levels[0].nei, diag[i], rhs[i], hi[i], lo[i], r);
      approximate(i, step);
      double change = largest(dx);
      if(!(change < 1e10)) die("GPU solver failed");
      run("add_correction", N, dx, hi[i], lo[i]);
      // the remaining error should be about change * step, but let us be careful
      double error = change * step * 100;
      if(error < precision) break;
      step = max(1e-10, min(precision / error, 1e-2));
      }
    printf("  %s: %d iterations\n", i ? "Y" : "X", iterations);
    }
  };

// '-solver gpu'
struct backend : solver_backend {
  multigrid_solver s;
  void analyze(const stencil_system& sys) override { s.prepare(sys); }
  void factorize(const stencil_system&, int) override {}
  void solve(const vector<double>&, vector<double>&) override { die("not used"); }

  void solve_precisely(const stencil_system&, int i, vector<ld>& x) override {
    s.solve(i, 1e-20);
    vector<double> hi(s.N), lo(s.N);
    s.hi[i].download(hi); s.lo[i].download(lo);
    x.resize(s.N);
    for(int k=0; k<s.N; k++) x[k] = ld(hi[k]) + lo[k];
    }
  };

// --- images ---

// the same as in gpu_kernels.cpp: see 'locate', and 'soft cuts'
const int max_steps = 24;
const int seam_size = 24;

// for the greater ones, the images would not be accurate
const ld max_depth = 50;

void flatten(vector<double>& to, const transmatrix& T) { for(ld x: T) to.push_back(x); }

// everything needed by the Bad Apple maker
struct renderer {

  // a part of the system which is drawn separately
  struct region {
    int first, qty;
    // whether its ends are exchanged since the last frame (0 or 1), or -1 if the last solution should not be used
    int seed = -1;
    ld cscale = 0, xcenter = 0, depth = 0;
    // the unknowns which are too deep (not all of them), starting from the deepest one
    vector<pair<ld, int>> too_deep;
    };

  multigrid_solver solver;
  vector<region> regions;

  // the images, their periods, and the steps used by 'locate'
  buffer images[2], periods, steps;
  int width[2], height[2], nperiods;
  vector<transmatrix> period_matrices;

  // For measure and find_change, the regions are divided into chunks, and the chunks between threads. chunk_owner is the
  // region of every chunk, and chunk_threads is the same as in gpu_kernels.cpp.
  buffer chunks;
  vector<int> chunk_owner;
  static const int chunk_threads = 64;

  // used by solve_visible: an earlier value of dx, how much the solution has changed since then in every chunk and
  // thread, and whether the solution for Y was started from the last frame
  buffer checked;
  vector<double> changes;
  bool seeded = false;
  // are there any points which are very close to the boundary?
  bool deep = false;

  // the parts of the regions, and how they are moved; see set_moves and set_seams
  buffer part_of, xmats, seam_first, seams;
  // the scale and the range of the integer coordinates, for the last region given to set_moves
  ld xscale;
  int xmin, xcount;

  // the output, and the arguments and results of other kernels
  buffer out, index, index_parts, candidates, points, result;

  // set_periods and set_image have to be called once, before the first frame
  void set_periods(const vector<transmatrix>& matrices) {
    init();
    period_matrices = matrices;
    nperiods = size(matrices);
    vector<double> data;
    for(auto& T: matrices) flatten(data, T);
    periods.upload(data);

    // the j-th step goes from distance j*log(16) to (j+1)*log(16)
    data.clear();
    for(int sign: {1, -1}) for(int j=0; j<max_steps; j++) for(int dir=-8; dir<=8; dir++) {
      ld power = std::pow(ld(16), j), ch = (power + 1/power) / 2, sh = sign * (power - 1/power) / 2;
      ld e = dir / (16 * power), s = sinh(e), h = sinh(e/2), hc = h * ch, hs = h * sh;
      transmatrix T = {
        1 + 2*h*h, s * sh, s * ch,
        -s * sh, 1 - 2*hs*hs, -2*hc*hs,
        s * ch, 2*hc*hs, 1 + 2*hc*hc
        };
      flatten(data, mul(T, ypush(sign * log(ld(16)))));
      }
    steps.upload(data);
    }

  void set_image(int id, const bitmap& b) {
    init();
    width[id] = b.s->w; height[id] = b.s->h;
    vector<color> data;
    data.reserve(b.s->w * (size_t) b.s->h);
    for(int y=0; y<b.s->h; y++) { auto row = b[y]; data.insert(data.end(), row.v, row.v + b.s->w); }
    images[id].upload(data);
    }

  // Solve for X (i=0) or Y (i=1), until the images do not change. If improve is set, continue; otherwise, start with the
  // last frame, or with 0. Y has to be known before X.
  void solve_visible(int i, bool improve = false) {
    auto& S = solver;
    const int N = S.N;
    S.iterations = 0;
    bool known = improve;
    if(!improve) {
      // if the last frame was too different for Y, it is also too different for X
      known = seeded = (i || seeded) && seed(i);
      if(!known) run("clear", N, S.hi[i]);
      run("clear", N, S.lo[i]);
      }
    checked.need(N * sizeof(double));

    bool good = false;
    for(int pass=0; pass<8 && !good; pass++) {
      // The scale of X should be approximately known. If it is not, guess that the regions are long; we check this later.
      if(!i && known) measure(true);
      else if(!i) for(auto& r: regions) r.cscale = .02;
      run("exact_residual", N, S.levels[0].nei, S.diag[i], S.rhs[i], S.hi[i], S.lo[i], S.r);
      // The next iterations to remember the solution (0 = already done), and to measure the change since then. When starting
      // from 0, more of them are always needed.
      int store = known ? 0 : 6, check = store + 3;
      if(!store) run("clear", N, checked);
      // The error is about 50 times smaller after three more iterations. So, if the change was at most 0.02 units,
      // the current error is much smaller than that.
      S.approximate(i, 1e-12, [&] (int iter) {
        if(iter == store) run("copy_solution", N, S.dx, checked);
        if(iter < check) return false;
        find_change(i);
        ld c = change(i);
        if(c < .02) return good = true;
        // This takes some time, so do it again only when we could be ready, even if every three iterations make the error
        // 1000 times smaller.
        int steps = c < 1e30 ? max(1, int(log(c / .02) / log(1000))) : 1;
        check = iter + 3 * steps; store = check - 3;
        if(store == iter) run("copy_solution", N, S.dx, checked);
        return false;
        });
      double correction = S.largest(S.dx);
      if(!(correction < 1e10)) die("GPU solver failed");
      // this was already the exact solution
      if(known && correction == 0) { good = true; break; }
      run("add_correction", N, S.dx, S.hi[i], S.lo[i]);
      known = true;
      // the scale could have been completely wrong, so check this again
      if(good && !i) measure(true), good = change(i) < .02;
      }
    printf("  %s: %d iterations%s\n", i ? "Y" : "X", S.iterations, good ? "" : ", but this is still not precise");
    }

  // The largest distance by which the points have moved, measured by find_change. For X, this uses cscale,
  // so it can be called again when it is corrected.
  ld change(int i) {
    ld res = 0;
    for(int k=0; k<isize(changes); k++) {
      // xscale / pi = 1 / cscale
      ld d = i ? ld(changes[k]) : changes[k] / regions[chunk_owner[k / chunk_threads]].cscale;
      if(!(d < 1e300)) return HUGE_VAL;
      res = max(res, d);
      }
    return res;
    }

  // compare dx with 'checked'
  void find_change(int i) {
    int n = size(chunk_owner) * chunk_threads;
    result.need(n * sizeof(double));
    auto& S = solver;
    run("measure_change", n, chunks, i, limit(), S.hi[1], S.lo[1], S.dx, checked, result);
    changes.resize(n);
    result.download(changes);
    }

  // Use the solution from the last frame; returns false if this is not worth doing. Even if the regions change only by single
  // pixels, the errors close to these pixels are large, and removing them takes as long as starting from 0. So, this helps
  // only when almost nothing has changed.
  bool seed(int i) {
    auto& S = solver;
    bool any = false;
    for(auto& r: regions) if(r.seed >= 0) any = true;
    if(!any || !S.old_n) return false;
    for(auto& r: regions)
      run("seed_solution", r.qty, r.first, r.seed, SX, S.levels[0].at,
        S.old_ids, S.old_at, r.seed >= 0 ? S.old_n : 0, S.old[i], S.hi[i]);
    // some pixels could be new
    for(int k=0; k<2; k++) {
      run("extend_solution", S.N, i, S.levels[0].nei, S.hi[i], S.dx);
      S.hi[i].swap(S.dx);
      }
    run("finish_seed", S.N, S.hi[i]);
    run("clear", S.N, S.lo[i]);
    run("exact_residual", S.N, S.levels[0].nei, S.diag[i], S.rhs[i], S.hi[i], S.lo[i], S.r);
    double from_last = S.total("dot_product", S.r, S.r), from_zero = S.total("dot_product", S.rhs[i], S.rhs[i]);
    return from_last < 1e-4 * from_zero;
    }

  // Compute the map; the regions should have first and qty given. First call solver.prepare, and then solve_y, which also
  // computes depth.
  void solve_y() {
    set_chunks();
    deep = false;
    solve_visible(1);
    // this is not enough if there are points which are very close to the boundary
    if(measure(false) > 30) {
      deep = true;
      solve_visible(1, true);
      measure(false);
      }
    }

  // points closer to the boundary than this are not drawn; the ones which matter are farther
  double limit() { return deep ? 1e-23 : 1e-15; }

  void solve_x() {
    solve_visible(0);
    measure(true);
    }

  // the band coordinate y, for Y = hi+lo
  static ld band_y(double hi, double lo) {
    static const ld pi = acos(ld(-1));
    if(hi > .5) return log(tan(pi/2 * ((1 - ld(hi)) - lo)));
    return -log(tan(pi/2 * (ld(hi) + lo)));
    }

  void set_chunks() {
    const int chunk_size = 1 << 14;
    vector<int> bounds;
    chunk_owner.clear();
    for(int i=0; i<isize(regions); i++) for(int at=0; at<regions[i].qty; at+=chunk_size)
      bounds.push_back(regions[i].first + at), chunk_owner.push_back(i);
    bounds.push_back(solver.N);
    chunks.upload(bounds);
    }

  // compute depth for all regions, and also cscale if we know X; returns the greatest depth
  ld measure(bool known_x) {
    int n = size(chunk_owner) * chunk_threads;
    result.need(4 * n * sizeof(double));
    auto& S = solver;
    run("measure_map", n, chunks, S.levels[0].nei, S.hi[0], S.lo[0], S.hi[1], S.lo[1], result);
    vector<double> data(4 * n), sx(regions.size(), 0), sy(regions.size(), 0), closest(regions.size(), .5);
    result.download(data);
    auto depth_of = [] (double z) { return z > 0 ? band_y(z, 0) : HUGE_VAL; };
    for(auto& r: regions) r.too_deep.clear();
    for(int i=0; i<n; i++) {
      int r = chunk_owner[i / chunk_threads];
      double z = data[4*i+2];
      sx[r] += data[4*i]; sy[r] += data[4*i+1]; closest[r] = min(closest[r], z);
      if(depth_of(z) > max_depth) regions[r].too_deep.emplace_back(depth_of(z), int(data[4*i+3]));
      }
    ld deepest = 0;
    for(int r=0; r<isize(regions); r++) {
      sort(regions[r].too_deep.rbegin(), regions[r].too_deep.rend());
      // X should change as fast as Y
      if(known_x) regions[r].cscale = sqrt(sx[r] / sy[r]);
      regions[r].depth = depth_of(closest[r]);
      deepest = max(deepest, regions[r].depth);
      }
    return deepest;
    }

  // the values of X or Y at the given unknowns, as hi, lo, hi, lo...
  vector<double> get(int i, const vector<int>& ids) {
    vector<double> data(2 * ids.size());
    index.upload(ids);
    result.need(data.size() * sizeof(double));
    run("gather", size(ids), index, solver.hi[i], solver.lo[i], result);
    result.download(data);
    return data;
    }

  // How different the image would be if it was moved by each of the given matrices. 'points' should contain 5 numbers for
  // each of the points to compare, see align_images.
  vector<double> evaluate(const vector<transmatrix>& cand, int npoints) {
    vector<double> data, res(cand.size());
    data.reserve(9 * cand.size());
    for(auto& T: cand) flatten(data, T);
    candidates.upload(data);
    // use enough threads even if there are not many candidates
    const int enough = 16384;
    int threads = max(1, min(npoints, enough / max(isize(cand), 1)));
    vector<double> sums(cand.size() * threads);
    result.need(sums.size() * sizeof(double));
    run("align_images", size(sums), threads, candidates, npoints, points, nperiods, periods, steps, result);
    result.download(sums);
    for(int i=0; i<isize(sums); i++) res[i / threads] += sums[i];
    return res;
    }

  // The i-th part of the region will be moved by moves[i], given at the point origins[i] of the axis of the band; any error
  // grows exponentially with the distance, so this should be close to the part. There are no passages between them yet.
  void set_moves(const region& r, const vector<transmatrix>& moves, const vector<int>& origins) {
    static const ld pi = acos(ld(-1));
    xscale = pi / r.cscale;
    int lo = floor(-r.xcenter * xscale) - 1, hi = ceil((1 - r.xcenter) * xscale) + 1;
    xmin = lo; xcount = hi - lo + 1;
    vector<double> data;
    for(int p=0; p<isize(moves); p++) {
      vector<transmatrix> mats(xcount);
      int origin = max(lo, min(hi, origins[p]));
      mats[origin-lo] = reperiod(moves[p], period_matrices);
      for(int dir: {-1, 1}) for(int i=origin+dir; i>=lo && i<=hi; i+=dir) {
        auto& M = mats[i-lo];
        M = mul(mats[i-dir-lo], xpush(dir));
        fixmatrix(M);
        M = reperiod(M, period_matrices);
        }
      for(auto& M: mats) flatten(data, M);
      }
    xmats.upload(data);
    set_seams(vector<int>(moves.size() + 1, 0), {});
    }

  // see 'soft cuts' in gpu_kernels.cpp
  void set_seams(const vector<int>& first, const vector<double>& data) {
    seam_first.upload(first);
    seams.upload(data);
    }

  // the frames at the given points, moved by the given parts
  vector<transmatrix> place(const region& r, const vector<int>& ids, const vector<int>& parts, bool blend) {
    auto& S = solver;
    vector<double> data(9 * ids.size());
    index.upload(ids);
    index_parts.upload(parts);
    result.need(data.size() * sizeof(double));
    run("place_points", size(ids), index, index_parts, int(blend), seam_first, seams, S.hi[0], S.lo[0], S.hi[1], S.lo[1],
      double(r.xcenter), double(xscale), xmin, xcount, xmats, nperiods, periods, steps, result);
    result.download(data);
    vector<transmatrix> res(ids.size());
    for(int i=0; i<isize(data); i++) res[i/9][i%9] = data[i];
    return res;
    }

  // draw the region with the given image
  void draw(const region& r, int image) {
    auto& S = solver;
    run("draw_map", r.qty, r.first, S.levels[0].nei, S.levels[0].at, SX, part_of, seam_first, seams, S.hi[0], S.lo[0], S.hi[1], S.lo[1],
      double(r.xcenter), double(xscale), xmin, xcount, xmats, nperiods, periods, steps,
      images[image], width[image], height[image], limit(), out);
    }
  };

}

}
