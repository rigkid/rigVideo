# rigVideo

![preview](examples/video/img/preview.png)

Video IO pack: webcam capture, file decode, filmstrip / still, ffmpeg CLI trim,
and page URL resolve via the pinned yt-dlp this pack deploys. CODE ONLY, leaf.

```cpp
auto& hub = rigkit::video::VideoHub::instance();
auto devices = hub.devices();
auto feed = hub.openWebcam(devices[0].index, 1280, 720);
```

Windows uses Media Foundation for decode when FFmpeg is off. Linux / Pi uses
V4L2 for cameras and FFmpeg for files when linked.

[API/docs](https://rigkid.github.io/rigVideo/)
