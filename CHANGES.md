# Changes in this fork

This file describes how this repository differs from
[the original newconformist](https://github.com/zenorogue/newconformist) by Zeno Rogue, as of its commit `d74bfd3`
(January 2, 2024, "newconformist updated to include the Bad Apple maker"). It is meant for the original author, and for
everybody who wants to work with the code. Users should rather start from [docs/bad-apple.md](docs/bad-apple.md) and
[docs/solvers.md](docs/solvers.md).

The changes were made in December 2026, for a 4K 60 FPS remake of the Bad Apple video. They were directed by Meni
Rosenfeld; the code and the documentation were written by Claude, an AI model made by Anthropic. They are available
under the same license as the original, GPL version 3 or later.

To see everything: `git diff d74bfd3 HEAD`, or `git log --reverse d74bfd3..HEAD` for the steps.

## What is original, and what is new

**The ideas and the main algorithm are original**: finding the conformal map by solving the discrete harmonic equations,
the band model, rings, branches, the automapper, all the drawing options, and the whole concept of the Bad Apple maker:
dividing frames into regions, cutting them in narrow places, and moving the tilings to match the previous frame. We
compute the same maps in faster ways, and extend the Bad Apple maker.

| File | Status |
|---|---|
| `solver.cpp` | new: common interface of the added solvers, CHOLMOD |
| `multigrid.cpp` | new: multigrid solver for the CPU |
| `gpu.cpp`, `gpu_kernels.cpp` | new: OpenCL and CUDA |
| `regions.cpp` | new: finding the regions of Bad Apple frames, and choosing the cuts; it replaces `compute_pixels`, `remove_line` and `split_and_process` of the original `badapple.cpp`, which visited all the pixels again after every cut |
| `make-tiling.py` | new: draws patterns with hexagons and heptagons |
| `badapple-render.sh` | new: renders a long video in parts |
| `tests/` | new: comparing the solvers |
| `docs/`, `CHANGES.md`, `.gitignore` | new |
| `badapple.cpp` | original, with large additions; the GPU version, which is between `#if CAP_GPU` and `#endif` after `process_frame`, is all new |
| `nconf.cpp` | original, with changes in the equations (`build_equations`), choosing the solver (`computemap`), `measure` (faster medians), and the new options |
| `btd.cpp` | original, with a more precise way of drawing far points (`far_equirectangular`) |
| `zebra.cpp` | original; the periods are computed again with more digits (`sharpen_zebra`) |
| `graph2.h` | original; two operators of `ipoint` |
| `Makefile` | original, with the new builds |
| `README.md` | original, with one section and a note at the top added |
| `mat.cpp`, `automapper.cpp`, `quincunx.cpp`, `spiral.cpp`, `triangle.cpp`, images, `LICENSE`, `CITATION.cff` | not changed |

## Problems found in the original

* **It did not compile** with GCC 13: `ipoint` had no `operator <`, needed by `std::set` and `std::map`.
* **Blurry images far from the center**: moving a point in distance *d* back to the center lost about exp(2*d*) of
  precision, visible from about *d* = 20. Such points are now moved in steps.
* **Less precision than `long double`**: `1./3` and `M_PI` are computed as `double`, and the zebra matrices were given
  with about 15 digits.
* **X and Y used different widths** of narrow branches (*w* and *w*+1 pixels), distorting the image deep inside them.
  The original equations are still the default; `-edge-boundary` turns on the corrected ones.
* **The Bad Apple maker did not take the best cut.** In `20 * (dist+1) / idist`, all the numbers are integers, so the
  result was 0 for every acceptable cut, and the first one was used. Now the best one is used.
* **The Bad Apple maker did not stop** when the input had fewer frames than expected, or when it was not read to the
  end.
* **Remains of earlier frames at the edges**: some pixels at the edges of regions were not drawn, or were drawn using
  undefined coordinates.

## What is different by default

The original command lines still work. Without any of the new options:

* **Mapping**: the original solver is still the default (except in the `nconf-cholmod` build). Its results are the same
  up to rounding: in our test shapes, Y is identical, and X differs by about 1e-12. This is visible only for points very
  far from the main path, which were not reliable before either.
* **Map files**: the format is the same, and we have checked that each version can load and draw the maps saved by the
  other one.
* **Still images**: they can differ in single pixels, and far from the center, where they are sharper.
* **Bad Apple maker**: the frames are **not** the same as before. The regions are cut in different places, since the
  best cuts are used, and the ones similar to the previous frame are preferred (`-badapple-cut-memory 1` turns this
  off); specks with fewer than 4 pixels are ignored (`-badapple-min-speck 0` turns this off); all the holes of a region
  are cut at once; and the edges are drawn correctly. In larger outputs, the width of the cuts is proportional to the
  size of the output.
* **Dependencies**: `make nconf` needs the same libraries as before.

## The additions

In the order of commits. Many of them can be used without the later ones, so they could also be merged separately.

| Commits | Change |
|---|---|
| `d4a7aa9` | the fix needed to compile |
| `b9a1522`, `ac53299` | the interface for solvers, and CHOLMOD as an optional dependency |
| `076de5c`, `433cd02`, `386fac1`, `69617f0` | more precision, both in computing the maps and in drawing |
| `576175c`, `ad219ca`, `77b32f3` | Bad Apple maker: any size, frame rate and length; faster searching for the boundaries and cuts |
| `7c85f67` | `-edge-boundary` |
| `37a2741` | Bad Apple maker: `-badapple-cut-ratio`, and using the best cut |
| `542bc3d` | multigrid solver, without new dependencies |
| `76268e8`, `ee84420`, `daa4521`, `4281f95` | optional GPU support: the solver, and then the whole Bad Apple maker |
| `c5acb70` | Bad Apple maker: correct edges |
| `72edad8` | `make-tiling.py` |
| `f64670f` | Bad Apple maker: rendering in parts, options of the encoder |
| `4bacca4` | Bad Apple maker on the GPU: soft cuts, better alignment |
| `abcc132` | Bad Apple maker: ignoring specks |
| `65f0110` | Bad Apple maker: cutting all the holes at once, fewer and better cuts of deep branches; using many CPU threads |
| `79eee00` | Bad Apple maker: showing the progress, and detecting that the program is stuck |
| `566ef55` | Bad Apple maker: `-badapple-cut-memory`, preferring the cuts from the previous frame |
| `728c95b` | Bad Apple maker: tiles in small regions of large videos, and more points to align them |
| `3ca1391` | Bad Apple maker: `-badapple-cut-exponent`, cutting small regions less |
| `6ab2932` | Bad Apple maker: choosing the cuts using only the boundaries of regions; creating the equations and the coarse grids on the GPU; preparing the next frame while the GPU is busy |
| `20413d7` | Bad Apple maker on the GPU: not computing digits which do not affect the image; starting from the solution of the last frame if almost nothing has changed |
| `a4b7f3f` | GPU solver: less than half of the memory traffic; `-gpu-profile` |
| `819d121` | Bad Apple maker on the GPU: using more threads to align the images and to measure the solutions; faster exact residuals |

The other commits change only the documentation, or clean up the code without changing what it does.

All the options are listed in [docs/bad-apple.md](docs/bad-apple.md#all-options), where the original ones are marked,
and in [docs/solvers.md](docs/solvers.md). How the solvers and the GPU code are organized is described
[there too](docs/solvers.md#for-developers).

### Soft cuts

This is the only addition which changes the mathematics, so here is how it works; see
[the guide](docs/bad-apple.md#choosing-the-cuts) for the reason and a picture.

1. The passages are found with the same rule as the original cuts, but with another ratio. They divide the region into
   parts (`find_soft_cuts`, `find_parts`). Nothing is removed from the region, and it is mapped as a whole.
2. For every part, find the isometry of the hyperbolic plane which moves the tiling to where it was in the previous
   frame (`gpu_choose_move`). Most candidates keep one of the points exactly in its place.
3. In every passage, the isometries on the two sides differ. One of them can be combined with any symmetry of the
   tiling, without changing the image; `match_frames` chooses the symmetry which makes them the most similar. The
   symmetries are found by checking which of the {7,3} tiling's ones preserve the given images (`find_symmetries`).
4. Points closer than 1.5 units to the line across the passage are moved gradually from one isometry to the other one
   (`blended_point` in `gpu_kernels.cpp`). So, the image is continuous but not exactly conformal there. Close to the
   ends of this line, where the two isometries are too different but the tiles are tiny, the transition is much sharper.

## Testing

* `tests/shapes.sh` maps 7 shapes, including rings, a fork and a maze. The results of `builtin`, `multigrid`, `cholmod`
  and `gpu` agree up to 0.001 hyperbolic units, in the distance up to 15 from the main path. Farther away, `builtin` is
  not precise enough to compare with.
* The equations and the coarse grids created by the GPU were compared with the ones created by the CPU, and they are the
  same.
* When the cuts are chosen by `regions.cpp`, the images are identical, in every pixel, to the ones made by the older
  version which visited all the pixels, if there are no holes. The cuts leading to holes can be a bit shorter now.
* The solutions used by the Bad Apple maker were compared with the ones computed to about 28 digits: no visible point
  was off by more than 0.004 hyperbolic units. Far from the center (about 20 units and more), the tiles can still be
  placed differently than in the older versions, since tiny movements of the center are multiplied by exp(distance)
  there.
* Images drawn by the GPU were compared with a separate computation in quadruple precision.
* The GPU code was developed with an emulated OpenCL device (PoCL). The CUDA version was then used on an RTX 4060, in
  WSL2, to render the whole Bad Apple video in 4K at 60 FPS (13,144 frames), which took about 4 hours. OpenCL has not
  been tested on a real GPU.
* Soft cuts were tested with synthetic animations, and tried on a part of the real video. They did not look good enough
  there, so the whole video was made with ordinary cuts.

## Questions for the original author

If you would like to merge any of this:

* Is it fine to have an optional CUDA build in a GPL project? CUDA libraries are not free software. The OpenCL version
  does not have this problem, and either one can be left out: only a small part of `gpu.cpp` depends on the choice.
* Would you prefer one pull request, or several smaller ones, as in the table above?
* Is it acceptable that the Bad Apple maker cuts the regions differently by default, or should the original behavior be
  preserved?
