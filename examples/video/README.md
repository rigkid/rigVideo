# video

![preview](img/preview.png)

`VideoHub` device list plus whether `ffmpeg` is on PATH. Open a camera from the
pack API; this window only reports what is plugged in.

```bash
cmake -S . -B build
cmake --build build --target video
./build/bin/video
```

Preview capture (optional): set `RIGKIT_CAPTURE_PREVIEW=1` before running; PNG lands in `build/bin/data/export/`.
