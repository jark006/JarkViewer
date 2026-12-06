<p align="center">
  <img src="images/ico.png" alt="JarkViewer" width="100">
</p>

<h1 align="center">🖼️ JarkViewer</h1>

<p align="center">
  <a href="https://github.com/jark006/JarkViewer/releases"><img src="https://img.shields.io/github/v/release/jark006/JarkViewer" alt="GitHub release"></a>
  <a href="https://github.com/jark006/JarkViewer/releases"><img src="https://img.shields.io/github/downloads/jark006/jarkviewer/total" alt="GitHub downloads"></a>
  <img src="https://img.shields.io/badge/OS-Windows%2010/11%2064%20bit-00adef.svg" alt="Windows 10/11 x64">
  <a href="LICENSE"><img src="https://img.shields.io/github/license/jark006/JarkViewer" alt="License"></a>
  <a href="https://deepwiki.com/jark006/JarkViewer"><img src="https://deepwiki.com/badge.svg" alt="Ask DeepWiki"></a>
  <a href="https://zread.ai/jark006/JarkViewer" target="_blank"><img src="https://img.shields.io/badge/Ask_Zread-_.svg?style=flat&color=00b0aa&labelColor=000000&logo=data%3Aimage%2Fsvg%2Bxml%3Bbase64%2CPHN2ZyB3aWR0aD0iMTYiIGhlaWdodD0iMTYiIHZpZXdCb3g9IjAgMCAxNiAxNiIgZmlsbD0ibm9uZSIgeG1sbnM9Imh0dHA6Ly93d3cudzMub3JnLzIwMDAvc3ZnIj4KPHBhdGggZD0iTTQuOTYxNTYgMS42MDAxSDIuMjQxNTZDMS44ODgxIDEuNjAwMSAxLjYwMTU2IDEuODg2NjQgMS42MDE1NiAyLjI0MDFWNC45NjAxQzEuNjAxNTYgNS4zMTM1NiAxLjg4ODEgNS42MDAxIDIuMjQxNTYgNS42MDAxSDQuOTYxNTZDNS4zMTUwMiA1LjYwMDEgNS42MDE1NiA1LjMxMzU2IDUuNjAxNTYgNC45NjAxVjIuMjQwMUM1LjYwMTU2IDEuODg2NjQgNS4zMTUwMiAxLjYwMDEgNC45NjE1NiAxLjYwMDFaIiBmaWxsPSIjZmZmIi8%2BCjxwYXRoIGQ9Ik00Ljk2MTU2IDEwLjM5OTlIMi4yNDE1NkMxLjg4ODEgMTAuMzk5OSAxLjYwMTU2IDEwLjY4NjQgMS42MDE1NiAxMS4wMzk5VjEzLjc1OTlDMS42MDE1NiAxNC4xMTM0IDEuODg4MSAxNC4zOTk5IDIuMjQxNTYgMTQuMzk5OUg0Ljk2MTU2QzUuMzE1MDIgMTQuMzk5OSA1LjYwMTU2IDE0LjExMzQgNS42MDE1NiAxMy43NTk5VjExLjAzOTlDNS42MDE1NiAxMC42ODY0IDUuMzE1MDIgMTAuMzk5OSA0Ljk2MTU2IDEwLjM5OTlaIiBmaWxsPSIjZmZmIi8%2BCjxwYXRoIGQ9Ik0xMy43NTg0IDEuNjAwMUgxMS4wMzg0QzEwLjY4NSAxLjYwMDEgMTAuMzk4NCAxLjg4NjY0IDEwLjM5ODQgMi4yNDAxVjQuOTYwMUMxMC4zOTg0IDUuMzEzNTYgMTAuNjg1IDUuNjAwMSAxMS4wMzg0IDUuNjAwMUgxMy43NTg0QzE0LjExMTkgNS42MDAxIDE0LjM5ODQgNS4zMTM1NiAxNC4zOTg0IDQuOTYwMVYyLjI0MDFDMTQuMzk4NCAxLjg4NjY0IDE0LjExMTkgMS42MDAxIDEzLjc1ODQgMS42MDAxWiIgZmlsbD0iI2ZmZiIvPgo8cGF0aCBkPSJNNCAxMkwxMiA0TDQgMTJaIiBmaWxsPSIjZmZmIi8%2BCjxwYXRoIGQ9Ik00IDEyTDEyIDQiIHN0cm9rZT0iI2ZmZiIgc3Ryb2tlLXdpZHRoPSIxLjUiIHN0cm9rZS1saW5lY2FwPSJyb3VuZCIvPgo8L3N2Zz4K&logoColor=ffffff" alt="zread"/></a>
</p>

<p align="center">
  <a href="README.md">中文</a> | English
</p>

**JarkViewer** is a native Windows image viewer with editing, annotation, batch processing and video / audio playback.

<p align="center">
  <a href="https://github.com/jark006/JarkViewer/releases/latest"><strong>Download the latest release</strong></a> ·
  <a href="#-installation-and-system-requirements">Installation</a> ·
  <a href="#-everyday-controls">Controls</a> ·
  <a href="#-format-support">Supported formats</a>
</p>

## ✨ Highlights

- **Portable**: one standalone executable, no installation; releases from `v2.0` onward need no additional VC++ runtime.
- **Broad format support**: JPEG / PNG, HEIC / AVIF / JPEG XL, camera RAW, animations and Live Photos.
- **Large-image browsing**: background decoding, thumbnail and neighbour preloading, with GPU scaling, rotation and transparency compositing. Oversized opaque bitmaps prepare display levels in the background and reuse cropped textures during zooming and panning; software rendering also reuses these levels for faster downscaling. Viewing at 100% preserves original pixels. Thumbnails for very large opaque JXL files reuse decoded images, avoiding a second full decode.
- **Color and metadata**: ICC color management, EXIF, and AI generation prompts and workflows.
- **Editing and batch processing**: crop, annotate, convert formats, resize, rotate and rename.
- **Media playback**: a standalone video / audio player with same-folder playlists, automatic sequential playback, hardware video decoding, seeking and an audio spectrum display.

![JarkViewer main window showing EXIF information, folder thumbnails and the navigator](images/preview.png)

Main window: EXIF information on the left, folder thumbnails at the bottom, and the navigator in the bottom-right corner.

## 🚀 Installation and system requirements

Supports **Windows 10 / 11 x64**. Choose any one of the following three options.

### 📥 Direct download

Download `JarkViewer.exe` from [GitHub Releases](https://github.com/jark006/JarkViewer/releases/latest) and run it. Extract compressed packages first.

Alternative downloads: [SourceForge mirror](https://sourceforge.net/projects/jarkviewer.mirror/), [Lanzou Cloud](https://jark006.lanzout.com/b0ko7mczg), [Baidu Cloud](https://pan.baidu.com/s/1ka7p__WVw2du3mnOfqWceQ?pwd=6666) (cloud extraction code: `6666`).

The main executable runs on its own. To use JarkViewer's File Explorer thumbnail extension, place `JarkThumbnailProvider.dll` in the same folder. See [File management and format association](#-file-management-and-format-association) for registration.

Settings are stored as XML in `JarkViewer.db` beside the executable. Existing settings carry over automatically when upgrading from 2.0.

### 📦 Winget

```powershell
winget install jark006.jarkviewer
```

### 🥄 Scoop

```powershell
scoop bucket add extras
scoop install extras/jarkviewer
```

<details>
<summary>🖥️ Older systems and runtime requirements</summary>

- Windows 8 / 8.1 x64 has been tested, but compatibility with future releases is not guaranteed.
- 32-bit systems, Windows 7 and earlier versions are not supported.
- Since `v2.0`, all dependencies are statically linked: no additional VC++ runtime is needed, and the application can also run in Windows PE. If a DLL is reported missing, check that you downloaded the correct release build.

</details>

## 🧭 Everyday controls

Drag an image into the window, use `Ctrl + O`, or pass a file path on the command line. When several files are dropped together, only the first is opened. You can then browse images in the same folder.

| Action | How |
| --- | --- |
| Next / previous image | `←` `→`, or click / use the wheel on the left or right window edge |
| Zoom | Wheel in the window center; numpad `5` toggles between 1:1 and fit-to-window |
| Pan | Mouse drag, or `W` `A` `S` `D` |
| Image info (EXIF) | Middle click, `TAB` or `I`; the panel updates immediately |
| Fullscreen | Double-click the window, `F` or `F11` |
| Exit fullscreen / quit | `ESC` exits fullscreen first, or quits in windowed mode; `Ctrl + W` quits directly |

<details>
<summary>⌨️ All image-viewing controls and shortcuts</summary>

| Action | How |
| --- | --- |
| Next / previous image | `Click/Wheel` on the left/right window edge, `←` `→`, `PgUp` `PgDn`, `Space` (next image when a still image is shown) |
| Zoom | `Wheel` in the window center. `↑` and `↓` zoom in and out around the window center. `5` (numpad `5`) toggles between 1:1 and fit-to-window |
| Rotate | `Click/Wheel` on the top-left or top-right corner, `Q` `E` |
| Pan | Mouse drag, `W` `A` `S` `D`; enable **Settings → General → Reverse WASD panning** to reverse keyboard panning |
| Image info (EXIF) | `Middle click`, `TAB` or `I` |
| Fullscreen | `Double-click the window`, `F`, `F11` |
| Slideshow | `P` (`ESC` stops it and exits fullscreen); order and interval are in Settings |
| Frame-by-frame (animations) | Top control bar, `J` previous `K` pause/resume `L` next |
| First / last image | `Home` / `End` |
| Delete | `Delete` (moves to the recycle bin; the confirmation can be turned off in Settings) |
| Open an image | `Ctrl + O`, or drag a file into the window (when several are dropped only the first is used; you can page through the folder afterwards) |
| Copy image | `Ctrl + C` |
| Print | `Click` the bottom-left corner, `Ctrl + P` |
| Edit and annotate | `Ctrl + E` |
| Batch processing | `Ctrl + B` |
| Rename | `Ctrl + R` |
| Split an animation | `Ctrl + S` saves every frame as a separate PNG |
| Settings | `F1` General, `F2` File association, `F3` Help, `F4` About |
| Exit fullscreen / quit | `ESC` exits fullscreen first, or quits in windowed mode; `Ctrl + W` quits directly |

</details>

The Help page in Settings (`F3`) also provides a shortcut reference.

### 🔎 Browsing features

- **Edge controls**: hover at either side to show previous / next, or at a corner for rotation, printing or settings; move away to hide them. Paused animations also show their top controls on hover.
- **High-refresh interaction**: panning, zooming and animations follow the active monitor's refresh timing and adapt when moving between displays. Idle pictures refresh on demand; achieved smoothness depends on hardware and input frequency.
- **Thumbnail strip**: hover near the bottom edge to show thumbnails from the same folder. Use the wheel or arrow keys to browse, or click to switch images; the strip hides when the pointer moves away.
- **Navigator**: the bottom-right panel shows the whole image and the visible area. Drag the box to move around, hide it with `✕`, or toggle it in Settings.
- **Display and window**: transparent areas use a checkerboard background. Window position, size, fullscreen / maximized state and monitor are remembered and shared by the image viewer and player.
- **Separate tool windows**: settings (including Help and About), printing, editing, batch processing and renaming open in separate windows with native Win32 title bars and borders. Controls respond to the first click after opening. As you drag a border, the layout updates to fit the new size. Text and controls keep their pixel size between redraws, and exposed areas along the inside edges use the current theme's background color. Close the tool window to interact with the main window again.
- **Software fallback**: when graphics hardware is unavailable, software rendering and CPU video decoding preserve the checkerboard and scaling rules. Playback performance depends on the CPU.
- **Scaling quality**: images, animations and video always use antialiasing below 100%, and preserve pixel alignment at 100%. Above 100%, **Settings → General → Smooth enlarged images** selects smooth filtering or nearest-neighbour sampling. Transparent images keep their checkerboard background, with filtering that reduces color fringes at transparent edges.
- **Languages and themes**: Simplified Chinese / Traditional Chinese / English / Japanese / Korean / Russian, following the system or selected manually, with light and dark themes.
- **Context menu**: copy EXIF / file path / image data, open the file location, and access file management, video export, printing, editing and other common actions.

## 🎬 Player (video / audio)

Open a video or audio file from the command line, drag-and-drop or the Open dialog to enter the standalone player window. Video and audio files are excluded from image browsing in the same folder.

Press `Space` to play / pause, use the wheel for volume, or drag the progress bar to seek. Video keyframes are previewed while dragging, with precise seeking on release.

<details>
<summary>🎮 All player controls and shortcuts</summary>

| Action | How |
| --- | --- |
| Play / pause | `Space`, or `click the picture` |
| Previous / next file | Bottom buttons, or `Ctrl + ←` / `Ctrl + →` (no wraparound; starts the chosen file from the beginning) |
| Playlist | Rightmost button, or `L`; click to select, double-click to play; when focused, `↑` / `↓` selects and `Enter` plays |
| ±5 seconds | `A` `D`, `←` `→` |
| Volume | `W` `S`, `↑` `↓`, `Wheel` |
| Single-frame stepping | `A` `D`, `←` `→` while paused (audio has no frames, so it jumps by 5 seconds) |
| Start / end | `Home` / `End` |
| Seek | Drag the progress bar (progress and time follow the pointer, video previews keyframes, exact landing on release) |
| Media info | `Middle-click`, `I` or `TAB` (path, size, duration, container, total bit rate, video/audio codec parameters) |
| Fullscreen | `Double-click the picture`, `F`, `F11` |
| Open another file | `Ctrl + O` (picking an image hands it back to the image viewer) |
| Exit fullscreen / quit | `ESC` exits fullscreen first, or quits in windowed mode; `Ctrl + W` quits directly |

</details>

- **Audio playback**: shows the file name directly below the live spectrum in larger text, with the full path beneath it in smaller text and the progress bar always visible. Embedded artwork is center-cropped into a circular record without a center hole; files without artwork use a record with grooves and a music-note label. Both rotate slowly above the spectrum and stop when paused. Clicking or dragging the progress bar preserves the previous playing or paused state.
- **Audio compatibility**: supports WAVE files preceded by ID3 tags, including files named `.mp3` with MP3 audio inside a WAVE container. Playback failures show a media decoding message.
- **Media timeline**: preserves original timestamps and skips the shared leading interval without audio or video data when starting or seeking. Relative audio/video timing is retained, and encoded black frames play normally. Progress shows the original timeline position. MKV and WebM files with nonzero start times advance the playlist at their original timeline endpoint.
- **Same-folder playback**: files in the current folder are listed in natural filename order, with video and audio grouped separately. Hidden/system files and subfolders are excluded. Dropping multiple files uses the first file as the entry point; it does not create a queue across folders.
- **End of playback**: automatically plays subsequent items and stops at the end of the list; `Space` restarts the current file. Automatic playback reports and skips files it cannot open; a failed manual selection stays on the error screen so you can choose another file.
- **Filename display**: the playlist, media information panel and audio screen text use system Thai font fallback to avoid missing-glyph boxes in Thai names.
- **Playlist interaction**: the list starts collapsed. Opening it reserves space on the right, fits the picture proportionally into the remaining area and keeps the controls visible, including in fullscreen. Double-clicking the playing item does nothing; a paused item resumes at its current position, and a finished item restarts. The wheel scrolls the list when over it; right-click to refresh without resetting playback. A deleted current file remains temporarily until you switch away.
- **Hardware video decoding**: prefers the GPU and automatically falls back to software when unsupported or decoding fails. If you see corruption or flicker, try disabling "Hardware video decoding" in Settings → General to compare.
- **Video rendering**: hardware frames can stay on the GPU and scale from their original resolution, reducing CPU readback, conversion and full-window uploads. Paused and static pictures refresh as needed.
- **Window resizing**: dragging the player border keeps video, spectrum, record animation and information layout updating. Paused pictures also redraw at the new size.

## 🖨️ Printing and editing

### ✏️ Editing and annotation

`Ctrl + E` opens the editor: rectangle, ellipse, arrow, line, brush, mosaic and text, with adjustable color, line width, font size and fill. Undo / redo, rotate / flip / invert and crop are also supported.

Save as a new file, copy to the clipboard or overwrite the original. PNG preserves transparency; transparent areas in JPG are flattened onto white.

### 📄 Print preview

Press `Ctrl + P` or click the bottom-left corner of the window to open print preview. Adjust brightness, contrast, inversion and color mode, then save an image file or continue printing.

- **Color / Gray**: color or grayscale output.
- **Document**: balances brightness, emphasizes text and reduces local shadows, suitable for photographed documents.
- **Dithering**: represents grayscale through the density of black pixels, suitable for dot-matrix and thermal printers.

Hover over the brightness or contrast slider to adjust it with the wheel: each notch changes the value by 1, within 0–200.

![Original images compared with Document and Dithering print modes](images/printerPreview.png)

The left pair demonstrates Document mode; the right pair demonstrates Dithering. Each pair shows the original first, followed by the processed result.

## 🗂️ Batch processing

Press `Ctrl + B` to process images in the current folder:

- **Convert formats**: including HEIC / AVIF / RAW inputs, with JPEG, PNG, WebP, BMP, TIFF and other output formats.
- **Resize**: by percentage, width, height, custom dimensions (stretching allowed), or maximum long edge (shrink only). Auto resampling uses area averaging when shrinking and Lanczos when enlarging.
- **Rotate / flip**.
- **Rename**: prefix + index.
- **Adjust brightness, contrast and color mode**; choose an output folder or process in place, with optional overwriting of existing files.

## 📁 File management and format association

- **Rename** (`Ctrl + R`): changes the base name while preserving the extension; rejects empty names, invalid characters, reserved device names and duplicates.
- **Copy / move to a target folder**: change the destination at any time. Existing files are preserved by using names such as `name (2).ext`; cross-drive moves copy first and delete the source after a successful copy.
- **External editor**: open the current image in a program specified in Settings.
- **Move to recycle bin**: the confirmation prompt can be disabled in Settings.
- **Explorer thumbnails**: `JarkThumbnailProvider.dll` provides thumbnails for JXL, AVIF, HEIC, macOS ICNS and other formats. Select formats on the File association page in Settings and apply to register the thumbnail extension for eligible formats. Windows Shell handles ICO, CUR, and ANI, which you can still associate with JarkViewer for opening. Thumbnail registration is skipped if the DLL is not beside the main executable.
- **File association list**: The default Settings window shows all extensions when the screen work area is large enough.
- **File properties**: opens the system properties dialog.

## 📹 Live Photos and video export

- **Live Photos**: recognizes iOS `livp` and Android MicroVideo / MotionPhoto (`jpg` / `heic` / `heif`). Opening one plays it once, then returns to the still image; press `Space` to replay. "Play Live Photo sound automatically" controls audio and is off by default.
- **Export video**: use "Export video" in the context menu to save embedded video without re-encoding: `.mov` from `livp`, or the trailing MP4 in Android Motion Photos. Directly opened video files can also be exported.

## 📂 Format support

| Type | Common formats |
| --- | --- |
| Images | JPEG, PNG, WebP, HEIC, AVIF, JPEG XL, SVG / SVGZ, PSD / PSB, Krita, OpenRaster, XCF, Aseprite, KTX / VTF, WMF / EMF and more |
| Animations | Aseprite, ANI, GIF, WebP, APNG, JPEG XL, AVIF |
| Icons and cursors | ICO, CUR, ANI, macOS ICNS |
| Live Photos | iOS LIVP, Android MotionPhoto / MicroVideo |
| RAW | Canon CR2 / CR3, Nikon NEF, Sony ARW, DNG and more |
| Video and audio | MP4, MKV, MOV, MP3, FLAC, WAV and more |

<details>
<summary>📋 Complete extension lists</summary>

- **Static**: `ani apng ase aseprite avif avifs blp bmp cur dds dib emf emz exr gif hdp hdr heic heif hif icns ico icon jfif jp2 jpe jpeg jpg jxl jxr kra ktx lep livp ora pbm pcx pfm pgm pic png pnm ppm psb psd psdt pxm qoi ras sr svg svgz tga tif tiff vtf wdp webp wmf wmz wp2 xcf`
- **Animated**: `ani ase aseprite gif webp png apng jxl avif`
- **Live**: `livp (iOS Live Photo) jpg/heic/heif (Android MicroVideo/MotionPhoto)`
- **Video**: `3gp avi evo flv m2ts m4v mkv mov mp4 mts mxf ts vob webm wmv`
- **Audio**: `aac ac3 aif aiff amr ape au caf dsf dts flac m4a m4b mka mp2 mp3 mpc oga ogg opus tak tta w64 wav wma wv`
- **RAW**: `3fr ari arw bay cap cr2 cr3 crw dcr dcs dng drf eip erf fff gpr iiq k25 kdc mdc mef mos mrw nef nrw orf pef ptx r3d raf raw rw2 rwl rwz sr2 srf srw x3f`

</details>

<details>
<summary>🧩 PSD / PSB compatibility</summary>

PSD / PSB prefers the saved compatibility composite. It supports 8/16-bit RGB, grayscale and CMYK (with embedded ICC color conversion), plus Raw, RLE, ZIP and ZIP prediction compression.

Without a saved composite, ordinary RGB layers can be composited with visibility, offsets, transparency and layer opacity preserved. Files with groups, masks, adjustment layers, layer effects or special blend modes still need to be saved in Photoshop with "Maximize Compatibility" enabled.

</details>

<details>
<summary>🎨 Painting, texture and vector format notes</summary>

- **Krita / OpenRaster**: reads the full merged image in `.kra` / `.ora`. A missing composite is a decode failure; a small thumbnail never replaces the original image.
- **GIMP XCF**: RGB, grayscale and indexed images; Raw / RLE / zlib; stable integer and floating-point precision; layer visibility, offsets, opacity, masks, groups and common RGB blend modes. Supports XCF v0–3 and v7–13. Development-version byte ordering, LCh modes, nondestructive filters and unsupported effects fail explicitly. Pass-through groups with opacity or masks are currently unsupported.
- **Aseprite**: RGB, grayscale and indexed sprites; all frames and durations, linked cels, palette changes, groups, 19 blend modes and embedded tilemaps. Missing external tilesets and scaled or fractional cel bounds are currently unsupported.
- **KTX / VTF**: supports common uncompressed KTX 1 pixels and BC1–BC7, plus common VTF 7.0–7.5 pixels and DXT blocks. RGB BC1 is opaque and RGBA BC1 preserves one-bit transparency, including their sRGB variants. Shows the highest resolution, unfolds cubemaps and displays VTF frames as texture arrays. KTX2, ETC / ASTC, volume textures and KTX arrays are currently unsupported. HDR textures use the DDS SDR display conversion.
- **WMF / EMF**: native Windows GDI and system fonts on a white background, rerasterized when zooming; compressed `.emz` / `.wmz` are supported. EMF+ records are currently unsupported. SVGZ uses the full SVG rendering pipeline.
- **Additional extensions**: `.wdp` / `.hdp` use JPEG XR; `.hif` uses HEIF.

</details>

## 💡 FAQ

### 🎨 Why do the colors look wrong?

ICC color management is enabled by default. It converts images from their embedded profile to the monitor's ICC profile, falling back to sRGB when a valid monitor profile is unavailable. Conversion to a narrower gamut may map or clip some colors.

To compare the display without color conversion, temporarily disable "ICC Color Management" in Settings → General.

### 🖼️ Why are File Explorer thumbnails missing?

Make sure `JarkThumbnailProvider.dll` is beside the main executable, then select formats on the File association page in Settings and apply. See [File management and format association](#-file-management-and-format-association).

### 🤖 Where are the AI generation prompts?

Press the middle mouse button, `TAB` or `I` to open the EXIF panel and view prompts or workflow JSON written by StableDiffusion WebUI / ComfyUI. This metadata may be removed when an online platform re-encodes the image.

### 🧠 Will memory usage keep growing? Why does browsing sometimes pause?

The cache evicts entries as needed, but large images can still use substantial memory. Uncached images take time to decode. Press `TAB` or the middle mouse button to see cache usage at the top of the EXIF panel.

<details>
<summary>💾 Cache budget and large-image preloading</summary>

- The default cache limit is 10 entries, with a budget of half of physical RAM.
- Images still in use are kept, and at least 2 entries remain. Large images or images used by other features can therefore temporarily take the cache over budget. Total application memory also includes the canvas, playback buffers and other data.
- Images that decode to several GB skip neighbour preloading; opening an uncached image still requires decoding.
- The EXIF panel also shows the cache budget, decode count, evictions and prefetch skips.

</details>

## 🛠️ Development and project resources

See the [developer documentation](docs/README.md) (in Chinese) for building, testing and module details, and [AGENTS.md](AGENTS.md) for AI collaboration rules.

Project guides and Q&A: [DeepWiki](https://deepwiki.com/jark006/JarkViewer) · [Zread](https://zread.ai/jark006/JarkViewer).

## 📜 License

This project is open source under the [GPL-3.0 License](LICENSE).
