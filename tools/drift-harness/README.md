# drift-harness

Checks that the compute H.264 encoder's reconstruction, which is its reference for the next frame, equals what a real decoder (ffmpeg's software H.264 decoder) reconstructs, **bit for bit, frame by frame**.

Any difference is drift. Every following P-frame is predicted from a picture the client does not have, so the error compounds until the next IDR, and Sunshine requests IDRs only on packet loss (`intra_period=32767`). `quality_test.sh` measures PSNR against the source, which cannot see this: a drifting encoder can still score 35+ dB.

```
./run.sh t720  "testsrc2=s=1280x720:r=60" 30 1280 720
./run.sh t1080 "testsrc2=s=1920x1080:r=60,hue=H=t*2:s=1.5,rotate=a=t*0.3:c=black,noise=alls=6:allf=t" \
         60 1920 1080 PAD=noise PROF=7 BR=15000000 BC250_FAST_MODE=0
# -> frames 60: bit-exact 60/60
#    decoded vs source PSNR: Y .. UV .. | last MB row: Y .. UV ..
```

It runs without a BC-250. On Mesa's lavapipe (software Vulkan), add `BC250_NO_EXPORT=1 BC250_H264_BACKEND=compute BC250_FORCE_TIER=0 BC250_GPU_TIMEOUT_MS=60000`:
- `BC250_NO_EXPORT=1`: lavapipe cannot allocate exportable DMA-BUF memory.
- `BC250_H264_BACKEND=compute`: on a non-BC-250 device the default backend is x264.
- `BC250_FORCE_TIER=0` and `BC250_GPU_TIMEOUT_MS=60000`: lavapipe is slow. Without them, frames hit the fence timeout and the governor emits P_Skip failover frames (every second frame), which also defeats the frame pairing.

With `visible_height < coded height` (1080 in 1088), the padding rows are filled per `PAD=zero|green|noise|rep` and the SPS cropping window is set, as Sunshine does with a 1080p capture.
