# Tau IMX219 camera

Tau's two-lane IMX219 on J9 feeds the V3s CSI-2 receiver and CSI0 bridge.
CSI0 can write Bayer frames directly to memory or pass them to the
hardware ISP. The ISP debayers the input, applies manual gains, offsets,
and optional 2D noise filtering, and writes NV12 or NV21.
[H.264 encoder bring-up](h264.md)

## Build

The ISP checkpoint is `f08bc97`. The follow-up was built with Buildroot
2026.08.2, Linux 7.1.13, and U-Boot 2024.07. From the Buildroot directory,
load the Tau recipe using the absolute path to this checkout.

```sh
make BR2_EXTERNAL=/absolute/path/to/v3s3 tau_defconfig
make all
```

For an existing kernel build, run `make linux-dirclean` after selecting
`tau_defconfig` so Buildroot extracts fresh sources and applies the
[Tau camera patches](linux/csi2-patches/) on the next `make all`.
The receiver patch uses the transmitter's link frequency to configure the
D-PHY. The IMX219 keeps a 456 MHz DDR link clock when binning changes its
pixel rate. The ISP capture patch reports full-range BT.601 YCbCr, which
matches the measured output in both NV12 and NV21.

## Capture a 1080p NV12 frame

Run on Tau as root. These commands use the combined media graph, select
the ISP link, and set the sensor and all downstream pads to 1080p RAW10.
The sensor sends live pixels with the test pattern disabled.

```sh
media=/dev/media0
media-ctl -d "$media" -p
sensor=$(media-ctl -d "$media" -e 'imx219 1-0010')
capture=$(media-ctl -d "$media" -e 'sun6i-isp-capture')

media-ctl -d "$media" -l \
  '"sun6i-csi-bridge":1->"sun6i-csi-capture":0[0],"sun6i-csi-bridge":1->"sun6i-isp-proc":0[1]'

v4l2-ctl -d "$sensor" -c horizontal_flip=0,vertical_flip=0
fmt=SRGGB10_1X10/1920x1080
media-ctl -d "$media" -V \
  "\"imx219 1-0010\":0[fmt:$fmt field:none],\"sun6i-mipi-csi2\":0[fmt:$fmt field:none],\"sun6i-csi-bridge\":0[fmt:$fmt field:none],\"sun6i-isp-proc\":0[fmt:$fmt field:none]"
v4l2-ctl -d "$sensor" -c test_pattern=0,horizontal_blanking=1528,vertical_blanking=683
v4l2-ctl -d "$capture" \
  --set-fmt-video=width=1920,height=1080,pixelformat=NV12 --get-fmt-video
v4l2-ctl -d "$capture" --verbose --stream-mmap=3 --stream-poll \
  --stream-count=1 --stream-skip=2 --stream-to=/tmp/tau-1080p.nv12
test "$(wc -c < /tmp/tau-1080p.nv12)" -eq 3110400
```

## Verified behavior

- RAW8 and RAW10 input both produced correct NV12 color bars at 640×480,
  1640×1232, and 1920×1080. All four Bayer orders passed the solid-pattern
  check. The 1080p NV21 check confirmed the expected swap of the chroma
  bytes relative to NV12.
- Three 1080p NV12 streams to `/dev/null` each delivered 300 frames at
  30.007 fps after two warm-up frames, with zero sequence gaps.
- The `sun6i-isp-params` node accepts `S6IP` metadata for Bayer gains,
  offsets, and 2D Bayer denoising. Gain and offset updates changed the
  image. Denoise thresholds reduced measured luma variations in
  a low-light scene. Both coefficient arrays reached the active
  registers. The tests could not isolate their individual effects on
  the image. The staging interface exposes manual settings and has no
  automatic exposure, white balance, or focus interface.
  [Paul's ISP driver overview](https://bootlin.com/blog/initial-allwinner-v3-isp-support-in-mainline-linux/)

## Known limits and recovery

- **Direct RAW capture after ISP use.** Starting the ISP changes the
  internal hardware route for the rest of the boot. Capture direct RAW
  through `sun6i-csi-capture` before the first ISP stream or reboot to
  recover direct RAW. The media graph can change its enabled links
  without restoring CSI DMA. [Paul's CSI driver notes](https://lkml.iu.edu/2109.1/04109.html)
- **Intermittent sensor probe.** The IMX219 sometimes returns `-EAGAIN`
  while the kernel reads its chip ID at boot. This also occurred with the
  raw-only build. If `/sys/bus/i2c/devices/1-0010/driver` is absent after
  that error, run `echo 1-0010 > /sys/bus/i2c/drivers_probe` as root and
  check the graph again.
- **DMA buffers under memory pressure.** On the original 16 MiB CMA
  configuration, repeated large captures to files could fail buffer
  allocation with free system memory. The H.264 image reserves 32 MiB
  and shares the ISP buffers with Cedrus. See the
  [allocation measurements and recording commands](h264.md#shared-buffer-recording-at-1080p--2026-12-03).
- **Full sensor resolution.** The ISP capture node is limited to
  3264×2448 and requires matching input and output dimensions. The
  IMX219's 3280×2464 mode exceeds that limit.
