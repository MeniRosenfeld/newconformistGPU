# Faster mapping: solvers and the GPU

*Everything described here is an addition of this fork, except the `builtin` solver.*

To find a mapping, newconformist has to solve a system of linear equations with one unknown per pixel (see "Algorithm"
in the [README](../README.md)). The original program uses Gaussian elimination, which becomes slow for large images.
This fork adds three other ways to solve the same equations. They are chosen with

`-solver <builtin|multigrid|cholmod|gpu>`

which should be given before the options which compute the mapping (`-cm`, `-mapat`, `-mapall`, `-badapple-i`...). For
example:

```bash
make nconf
./nconf -solver multigrid -mim shape.png -mapall -sma shape.maps
```

| Solver | Origin | Build with | Notes |
|---|---|---|---|
| `builtin` | original | `make nconf` | Gaussian elimination. The default. |
| `multigrid` | added | `make nconf` | Needs no additional libraries. The easiest way to get faster mapping. |
| `cholmod` | added | `make nconf-cholmod` | A direct sparse solver from [SuiteSparse](https://github.com/DrTimothyAldenDavis/SuiteSparse) (`libsuitesparse-dev` in Debian and Ubuntu). The default in this build. |
| `gpu` | added | `make nconf-opencl` or `make nconf-cuda` | The same method as `multigrid`, on a graphics card. |

Every build contains `builtin` and `multigrid`. The saved map files have the same format in all cases, also the same as
in the original program.

As an example, mapping a 600x600 square (360,000 unknowns) with a single CPU thread took 76 seconds with `builtin`, 2.7
seconds with `multigrid`, and 1.8 seconds with `cholmod`; `multigrid` used the least memory. The difference grows with
the size of the image. Long and narrow shapes are much easier for `builtin` than squares.

With `cholmod`, tell the BLAS library to use a single thread, e.g., with `OPENBLAS_NUM_THREADS=1`; if there is more to
do, run several processes in parallel instead.

## Using the GPU

The GPU has to support double precision. There are two versions, made from the same source:

* **OpenCL**: `make nconf-opencl`. Not limited to NVIDIA. Needs the graphics driver and `ocl-icd-opencl-dev`.
* **CUDA**: `make nconf-cuda`. NVIDIA only. Needs the CUDA Toolkit; if it is not in `/usr/local/cuda`, use
  `make nconf-cuda CUDA_PATH=<directory>`. This is the version to use in WSL2 (Linux inside Windows), where NVIDIA
  usually does not provide OpenCL. See the [Bad Apple guide](bad-apple.md#windows) for the installation steps.

`-gpu-device <number>` chooses another graphics card (default: 0). The name of the one which is used is printed at the
start. `-gpu-profile` prints the time taken by every kernel at the end.

What is done on the GPU:

| | Mapping | Finding how to move the image | Drawing |
|---|---|---|---|
| Still images (`-mapat`, `-mapall`, `-export`...) | GPU | not needed | CPU |
| Bad Apple maker (`-badapple-i`) | GPU | GPU | GPU |

The time is proportional to the number of pixels. Expect the program to use about 230 bytes of GPU memory and 300 bytes
of normal memory per mapped pixel for still images. The Bad Apple maker needs about 270 bytes of GPU memory per pixel,
and 4 bytes per pixel of the two patterns: about 2.2 GB for a 2880x2160 picture with 8192x8192 patterns.

## Precision

* `-edge-boundary` (added; give it before computing the mapping) puts the boundary at the edges of pixels for both
  coordinates. In the original equations, a limb which is *w* pixels wide has width *w* for X, but *w*+1 for Y, so the
  image is more and more distorted as we go deeper into a narrow branch. This is off by default, so that the results
  stay the same as in the original.
* Points far away from the main path (in the hyperbolic distance) need more digits: every unit of the distance costs a
  factor of *e*. The added solvers compute additional digits when necessary. The CPU version draws correctly up to about
  33 units, and the GPU version of the Bad Apple maker up to about 50. With the `builtin` solver, points farther than
  about 20 units are not reliable.
* In the GPU version of the Bad Apple maker, the solver stops when the points no longer move: all the points which are
  drawn should be within a small fraction of 0.02 units from the exact solution of the equations (at most 0.004 in our
  tests). Digits which would not change the image are not computed. Static images are still computed to the full
  precision.

## Testing

`tests/shapes.sh <nconf binary> <output directory> [options]` maps a set of shapes, and
`tests/compare_maps.py <map file> <map file>` tells how different two results are, as distances in the hyperbolic plane.
For example:

```bash
tests/shapes.sh ./nconf /tmp/a
tests/shapes.sh ./nconf /tmp/b -solver multigrid
tests/compare_maps.py /tmp/a/ring.maps /tmp/b/ring.maps
```

## For developers

The source files:

* `solver.cpp` puts the equations in a symmetric form shared by X and Y (`stencil_system`). A solver is a class with a
  small interface (`solver_backend`), which knows nothing about shapes or images. The added solvers do not support
  `pretty_borders` (which can be set only in the code); `builtin` is used then.
* `multigrid.cpp` contains the conjugate gradient method, preconditioned by multigrid. The coarse grids do not connect
  limbs which are separated by a thin gap.
* `gpu.cpp` runs the same method on the GPU. It also creates the coarse grids there, and they are the same as the ones
  created by `multigrid.cpp`; only the last ones are left to the CPU, which is faster when they are so small. The
  preconditioner works in single precision, the rest in double precision, and the final result is a sum of two doubles,
  since GPUs have no `long double`. For the Bad Apple maker, `renderer` also aligns and draws the images.
* `gpu_kernels.cpp` is the code executed on the GPU. It is compiled when the program starts, as OpenCL C or CUDA C++; a
  few macros at the top hide the differences.
* `regions.cpp` finds the regions and chooses the cuts, on the CPU. In `badapple.cpp`, `gpu_process_frame` is the GPU
  version of processing a frame: `gpu_map_regions` computes the maps, and then `region_drawer` aligns and draws every
  region.

### Speed of the GPU solver

* The speed is limited by the memory of the GPU, so the kernels are written to access it less. Points far from the
  boundary (over 99% of a typical frame) have 4 neighbors with the same weights, so a single number describes their
  equations (`make_links`). Consecutive steps are done by one kernel where possible; for example, the last step of
  smoothing also computes a scalar product. One iteration needs about 250 bytes per point.
* To see which kernels take the most time, use `-gpu-profile`. The program waits for every kernel then, so it is slower.

### When the Bad Apple maker stops the solver

* `renderer::solve_visible` measures how much every point has moved during 3 iterations, as a distance in the hyperbolic
  plane (`measure_change`), and stops when this is less than 0.02 everywhere. These iterations also make the error about
  50 times smaller, so the remaining one is much less than that.
* The solver starts from the solution of the last frame (`renderer::seed`) if this is a much better start than zero,
  which is the case only if almost nothing has changed. When a boundary moves even by a single pixel, the old solution
  is completely wrong in the pixels next to it, in the hyperbolic metric. The solver gains a constant number of digits
  per iteration, so 2 or 3 correct digits elsewhere do not help; in our tests, such a start took slightly more
  iterations than zero.
