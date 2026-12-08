# OpenKJ 2.0.8 – YouTube + AI vocal removal mod

This is OpenKJ 2.0.8 with two additions:

1. **Add songs from YouTube.** Press the **YouTube** button beside the library search box (or
   Karaoke → *Add song from YouTube…*, Ctrl+Y). Search, or paste a YouTube link, pick a video,
   check the Artist/Title, and click **Download and add to singer…**. The video is saved to
   `Music\OpenKJ_YouTube`, added to your song database (Song ID shows "YouTube"), and the normal
   "add to singer" window opens. "Karaoke versions" adds the word *karaoke* to the search.
2. **AI vocal removal.** When a video still has the singer's voice, tick
   *Make AI vocal-removed versions*. Two versions are made in the background:
   * **No vocals** – all singing removed (UVR MDX-Net Inst HQ 3 model)
   * **No lead** – lead singer removed, backing vocals kept (UVR MDX-Net Karaoke 2 model)

   Progress shows in the status bar. Choose the version with the **Vocals** selector next to
   Key/Tempo; you can switch while the song plays. Any video song already in your library can be
   processed too: right-click it → *Make AI vocal-removed versions*.

Processing takes roughly 1–4 minutes per song on a typical PC (faster with a DirectX 12 graphics
card, which is used automatically). Greyed-out entries in the Vocals list mean that version
hasn't been made yet for the playing song.

If YouTube searches or downloads stop working, click **Update YouTube downloader** in the
YouTube window (it also checks for updates by itself once a day).

## What's bundled (in `tools\` and `models\` of the install folder)

| Component | Purpose | License |
|---|---|---|
| yt-dlp.exe | YouTube search/download | Unlicense |
| deno.exe | JavaScript runtime yt-dlp needs for YouTube | MIT |
| ffmpeg.exe | audio extraction / remux | GPL |
| okj-vocalsep.exe | AI separation (this repo, `src/vocalsep`) | GPL |
| onnxruntime.dll, DirectML.dll | neural network runtime | MIT |
| UVR-MDX-NET-Inst_HQ_3.onnx, UVR_MDXNET_KARA_2.onnx | separation models from Ultimate Vocal Remover | see UVR project |

Downloading from YouTube may go against YouTube's terms of service; use it for your own
home karaoke.

## Building the Windows installer

Push this repository to GitHub. The workflow `.github/workflows/windows-youtube-build.yml`
runs automatically (or from the Actions tab → *Run workflow*) and produces
`OpenKJ-2.0.8-youtube-64bit-setup.exe` as a downloadable artifact (about 25 minutes).

Linux build: `cmake -B build -DSPDLOG_USE_BUNDLED=ON -DONNXRUNTIME_INCLUDE_DIR=<ort>/include
-DONNXRUNTIME_LIB_DIR=<ort>/lib && cmake --build build`, then put `okj-vocalsep` in a `tools`
folder beside the `openkj` binary, the models in `models`, and have `yt-dlp`, `deno` and
`ffmpeg` on the PATH.
