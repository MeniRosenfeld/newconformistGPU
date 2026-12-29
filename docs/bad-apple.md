# The Bad Apple maker

This part of newconformist takes a black and white video, and covers the black and the white areas of every frame with
hyperbolic tilings.

* **Original**: Zeno Rogue made [a hyperbolic version of Bad Apple!!](https://www.youtube.com/watch?v=P9EZy8ZzlVU) with
  it ([making of](https://www.youtube.com/watch?v=NGixk6jVVNM)). It worked with one specific video (480x360, 30 FPS,
  6572 frames), on the CPU.
* **Added in this fork**: videos of any size, frame rate and length; running on the GPU; fewer visible cuts; rendering
  long videos in parts; the script creating the patterns; this guide.

Contents: [How it works](#how-it-works) · [Quick start](#quick-start) · [Windows](#windows) · [Full guide](#full-guide)
· [Choosing the cuts](#choosing-the-cuts) · [All options](#all-options) ·
[Problems and solutions](#problems-and-solutions)

## How it works

Every frame is processed as follows. The steps marked with **+** are additions; the others come from the original
program, although some were made faster.

1. Divide the frame into black and white pixels.
2. **+** Remove tiny specks, which are usually noise.
3. Find the connected regions. Regions which are not simple enough are cut: the ones with holes always, and the others
   in narrow places.
4. Map every region to the hyperbolic plane (see "Algorithm" in the [README](../README.md)). **+** On the GPU, all the
   regions of a frame are solved together.
5. Choose how to move the tiling in every region, so that it is as similar as possible to the previous frame. **+** With
   *soft cuts*, the parts of a region can be moved independently (see [below](#choosing-the-cuts)).
6. Draw the tilings, and send the frame to ffmpeg.

## Quick start

You need `ffmpeg`, a video, and two patterns named `badapple-black.png` and `badapple-white.png`, for the black and the
white areas.

```bash
make nconf
mkdir -p render
./make-tiling.py render/badapple-black.png --tiles 000000 --lines ffffff
./make-tiling.py render/badapple-white.png --tiles ffffff --lines 000000
FROM=0 TO=10 ./badapple-render.sh ./nconf video.mkv render -solver multigrid
```

This renders the first 10 frames to `render/video-0-10.mkv`. Large videos need a GPU to be practical; then, build with
`make nconf-cuda` or `make nconf-opencl` (see [solvers.md](solvers.md)), and use that binary and `-solver gpu`.

## Windows

Newconformist is a Linux program, but it works in WSL2, together with an NVIDIA GPU.

1. Update the NVIDIA driver in Windows. Do not install any NVIDIA driver inside Linux.
2. In PowerShell, run `wsl --install -d Ubuntu-24.04`, and restart if asked. Everything below is done in the Ubuntu
   window. `nvidia-smi` should show your graphics card there.
3. Install the tools:

   ```bash
   sudo apt update && sudo apt install -y build-essential git curl ffmpeg libgd-dev libsdl1.2-dev python3-numpy python3-pil
   ```

4. Install the needed parts of CUDA. They can be taken from conda-forge, without installing the whole toolkit;
   everything goes to `~/cuda`:

   ```bash
   curl -L https://github.com/mamba-org/micromamba-releases/releases/latest/download/micromamba-linux-64 -o ~/micromamba && chmod +x ~/micromamba
   ~/micromamba create -y -p ~/cuda -c conda-forge --override-channels cuda-version=12.9 cuda-nvrtc-dev cuda-driver-dev cuda-cudart-dev
   ```

5. In the directory of newconformist, build it. Warnings about unused results are harmless.

   ```bash
   make nconf-cuda CUDA_PATH=$HOME/cuda
   ```

All of this is permanent. Windows disks are visible as `/mnt/c` etc., but working in the Linux home directory is faster.
To open the current directory in Windows, run `explorer.exe .`

## Full guide

### 1. Patterns

Any image of a periodic tiling in the Poincaré disk model can be used, if it has the periods of HyperRogue's Zebra
pattern. `make-tiling.py` (added; needs NumPy and Pillow) draws a tiling with regular hexagons and heptagons, similar to
the one in the original video:

`./make-tiling.py <output.png> [--size 8192] [--tiles RRGGBB] [--heptagons RRGGBB] [--lines RRGGBB] [--width 0.042]`

`--heptagons` gives the heptagons a different color, and `--width` is the width of the lines in hyperbolic units. Use a
large size for large videos.

### 2. The video

The size of the output is the size of the input. If there are bars on the sides, cut them off, or they will be tiled
too; they can be added again later. For example, for a 2880x2160 picture inside a 3840x2160 video:

```bash
ffmpeg -i original.mkv -an -vf "crop=2880:2160,format=yuv420p" -c:v libx264 -preset veryfast -qp 0 input.mkv
```

### 3. Test

Render a few seconds first, from a place with a lot of movement:

```bash
FROM=1800 TO=1920 ./badapple-render.sh ./nconf-cuda input.mkv render \
  -solver gpu -edge-boundary -badapple-cut 4 -badapple-cut-ratio 20 -badapple-cut-exponent 1 \
  -badapple-encode "-vf pad=3840:2160:480:0 -c:v libx264 -crf 14 -pix_fmt yuv420p"
```

Here `pad` adds the side bars back. The log contains the time taken by each stage, in seconds, for every frame:
`grep ^times render/part-1800-1920.log`

Frames differ a lot, so the time per frame should be estimated using a few places in the video. As an example, 20 frames
of a 2880x2160 picture took 1.15 seconds each on an RTX 4060: 0.90 for solving the equations, 0.10 for drawing, 0.08 for
aligning, and 0.07 for the rest. At this speed, a video with 13,144 frames takes a bit more than 4 hours.

While the GPU is working, the CPU prepares the next frame and writes the previous one; the time this takes is in the
lines `in the background`, and it matters only if the first line shows a long time in "waiting for the frame" or
"writing". In WSL2, `nvidia-smi` shows how much the GPU is used; the list of processes in the Windows Task Manager may
not show it.

### 4. The whole video

Run the same command without `FROM` and `TO`. `badapple-render.sh` (added) renders the video in parts of 300 frames
(change this with `PART=<frames>`):

* Every minute (`PROGRESS=<seconds>`), it prints how much is done, the time per frame, and the estimated remaining time,
  for the current part and for the whole video.
* If the GPU version does nothing for 20 minutes (`STUCK=<seconds>`, 0 to turn this off), the part is started again, up
  to twice. The log of the failed attempt is kept in `part-*.stuck-*.log`; its end shows what was done last.
* If it is interrupted, run the same command again: the finished parts are kept. There is no jump between the parts.
* **After changing any options or the program, use a new directory** (copy the two patterns there). Otherwise the parts
  finished earlier would be used as they are.

### 5. Sound

The result has no sound. Take it from the original video (the number in the first name is the number of frames):

```bash
ffmpeg -i render/video-0-13144.mkv -i original.mkv -map 0:v -map 1:a -c copy -shortest final.mkv
```

## Choosing the cuts

A single image cannot stay in place everywhere in a large region while the shape of this region is changing. If one end
of the region matches the previous frame, the other end jumps. The original solution is to cut the regions in narrow
places, so each piece can follow its own part of the picture; the cuts are visible as lines without tiles.

The original program chooses the cuts in every frame separately, so they can flicker: a cut appears, disappears, or
jumps to another place. Here, the cuts similar to the ones in the previous frame are preferred (`-badapple-cut-memory`).
In a noisy synthetic animation, this reduced the number of cuts which appear or disappear from 1.1 to 0.05 per frame.

This fork also adds *soft cuts*, which are off by default, and experimental: whether they look better depends on the
video. The region is still mapped as a whole, so there is no line. But it is divided into parts in its narrow passages,
every part is moved independently, and the tiles in the passages are bent a bit to connect them. The symmetries of the
tiling are used to keep the bending small.

![ordinary cuts and soft cuts](cuts.png)

*Left: ordinary cuts (`-badapple-cut-ratio 20`). Right: soft cuts
(`-badapple-cut-ratio 1000 -badapple-soft-cut-ratio 8`). The ball still needs an ordinary cut on the right, because it
makes a hole in the black region.*

How much the image jumps, measured in a short synthetic animation of this figure (tiles smaller than 8 pixels are not
counted):

| Settings | Points which moved by more than about 1/4 of a tile per frame | Lines |
|---|---|---|
| `-badapple-cut-ratio 20` | 11% | many |
| `-badapple-cut-ratio 1000` | more than 50% | few |
| `-badapple-cut-ratio 1000 -badapple-soft-cut-ratio 8` | 15% | few |

* `-badapple-cut-ratio`: how much longer than the cut the way around has to be. Lower = more lines, less movement. Try
  values from 10 to 80.
* `-badapple-cut-exponent`: jumping tiles are the most visible in large regions, and lines are the most visible in small
  ones, so it is better to cut small regions less. With this option, `-badapple-cut-ratio` is for a region as large as
  the whole image, and the ratio used is *ratio* · (*size of the image* / *size of the region*)<sup>*exponent*</sup>,
  where the size is the square root of the area. For example, with the ratio of 20 and the exponent of 1, a region with
  1/4 of the area of the image uses 40, and one with 1/100 of the area uses 200. 0 = the same ratio for all regions.
* `-badapple-cut-memory`: how much the cuts from the previous frame are preferred. With 2, a cut created at the ratio of
  20 can remain until the ratio is 10.
* `-badapple-soft-cut-ratio`: the same for soft cuts. Values from 6 to 10 are reasonable; below 6, tiles are bent in
  clearly visible places.
* `-badapple-cut`: the width of the lines. The default is proportional to the height (18 pixels for 2160 lines); 4 is
  enough in large videos.

## All options

Options have to be given before `-badapple-i`, which does the actual work.

### Original options

These were not described in the original documentation, so the descriptions are ours.

| Option | Meaning |
|---|---|
| `-badapple-i <from> <to> <output>` | Render the frames `<from>` to `<to>`-1, using `badapple-black.png` and `badapple-white.png` in the current directory. |
| `-badapple-seg <n>` | Render the `<n>`-th scene of the original 6572-frame video, to `bad-apple-nconf2-<n>.mp4`. |
| `-badapple-seg-info` | Compare the lengths of these scenes with the expected ones (needs `mp4info`). |
| `-badapple-scale <factor>` | The output is larger than the input by this factor. |
| `-badapple-flags <n>` | The sum of: 1 = do not align with the previous frame; 2 = show all the attempts to align it; 4 = show the successful ones. 2 and 4 work only without the GPU. |
| `-badapple-states` | Use together with 2 or 4 above: create a video of these attempts instead of the normal one. Not with the GPU. |

### Added options

| Option | Default | Meaning |
|---|---|---|
| `-badapple-in <video> <width> <height> <frame rate>` | `../bad-apple.mkv` 480 360 30 | The input. The size has to be the actual size of the video. `badapple-render.sh` sets this automatically. |
| `-solver gpu` | `builtin` | Do all the main steps on the GPU; see [solvers.md](solvers.md) for this and the other solvers. |
| `-edge-boundary` | off | Less distortion in long narrow branches. Recommended if there are few cuts. |
| `-badapple-cut <pixels>` | 3 * | The width of the cuts. |
| `-badapple-cut-ratio <ratio>` | 20 | When to cut; see above. Regions with holes are cut anyway, and so are the branches which are too deep for the available precision (on the GPU, only if they are wide enough for the tiles to be visible). |
| `-badapple-cut-exponent <exponent>` | 0 (off) | Cut small regions less; see above. |
| `-badapple-cut-memory <factor>` | 2 | How much better the cuts similar to the ones in the previous frame are considered to be. 1 = choose the cuts in every frame separately, as in the original. |
| `-badapple-soft-cut-ratio <ratio>` | 0 (off) | Soft cuts; see above. Needs `-solver gpu`. Works best with patterns having the symmetries of the {7,3} tiling, such as the ones created by `make-tiling.py`. |
| `-badapple-min-speck <pixels>` | 4 * | Specks with fewer pixels are ignored: the region around covers them. 0 = keep all. |
| `-badapple-min-region <pixels>` | 100 | Regions with fewer pixels are left without tiles. This does not depend on the size of the output, since smaller details are visible in larger videos. |
| `-badapple-encode <options>` | `"-pix_fmt yuv420p -codec:v libx264"` | The options given to ffmpeg for the output. |
| `-badapple-nopng` | off | Do not save every frame as `testing*.png`. |
| `-badapple-progress <seconds> <end> <limit>` | off | Print the progress to stderr every `<seconds>`; `<end>` is the last frame of the whole video, if only a part of it is rendered now. With the GPU, exit with the code 3 if nothing is done for `<limit>` seconds (0 = never). |
| `-badapple-save-state <file>`, `-badapple-load-state <file>` | | Remember where the tiles were after the last frame, and continue from there. This is what `badapple-render.sh` uses to connect the parts. |

(*) at the height of 360; larger in larger outputs. The width of the cuts is proportional to the height, and the size of
specks is an area, so it is proportional to its square. The values 3, 20 and 100 come from the original program, where
they could not be changed.

## Problems and solutions

* **The rendering stops for no reason**: turn off sleep mode in Windows for the time of the rendering; the GPU might not
  work in WSL2 after waking up. Then run the same command again.
* **The tiles jump between frames**: use a lower `-badapple-cut-ratio`, or try soft cuts.
* **The cuts flicker**: increase `-badapple-cut-memory`.
* **White or black lines without tiles**: these are the cuts. Make them thinner with `-badapple-cut`.
* **Pieces of the figures without tiles**: decrease `-badapple-min-region`.
* **Small blocks without tiles near the edges**: cuts caused by noise in the video. Increase `-badapple-min-speck`. The
  number of cuts can be checked with `grep -c "removing line" render/part-*.log`.
* **Small details disappear completely**: decrease `-badapple-min-speck`.
* **Changing the options has no effect**: the parts finished earlier are reused; use a new directory.
* **"this state is for other settings"**: the saved state comes from a video of another size, another solver, or an
  older version of the program.
* **CUDA error 222 (unsupported PTX)**: update the NVIDIA driver.
