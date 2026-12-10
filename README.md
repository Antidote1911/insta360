# insv360

[Lire en français](README.fr.md)

insv360 turns footage from the two lenses of an Insta360 X5 into a single 360° video with the camera’s original audio. On Linux, you can export a whole recording for editing in DaVinci Resolve, trim it to a few highlights, or join clips into one video.

The project has been tested with X5 `.insv` files recorded in **standard 360 video mode** on firmware v1.10.7. Compatibility with other cameras and recording modes is unverified.

![insv360 main window](docs/screenshot.png)

## Build and launch

You’ll need CMake 3.21 or later, a C++20 compiler, pkg-config, Qt 6 (including LinguistTools), the FFmpeg development libraries, and a graphics driver with OpenGL 4.5 support. The [build notes](TECHNIQUE.md#compilation) list the required libraries.

From the project directory, run:

```sh
./build.sh
./build/insv360
```

The first build also compiles the bundled stitching library. On later launches, just run `./build/insv360`.

## Export your first video

The app opens in English the first time. Choose **Français** from the **Language** menu in the top bar to switch immediately. The app remembers your choice, including for command-line help and messages.

1. **Open a recording.** Drag your `.insv` file into the window, or click **Add…** in the **Media** panel. Click the filename to preview it.
2. **Click Export** at the top right to open **Export settings**. **ProRes 422 LT** is a good starting point for editing. Choose **Match source resolution** to match the source resolution and **Original track (copy)** to keep the original audio.
3. **Choose where to save.** Leave **Folder** empty to save next to the original. If two recordings in different folders have the same name, saving each beside its original also keeps their exports separate.
4. **Click Start export** in the dialog. With an empty timeline, the selected recordings are exported in full. For example, `Ride.insv` becomes `Ride_360.mov` in ProRes or `Ride_360.mp4` in H.265 or H.264.

## Look around in the preview

Press **Space** to play or pause. With **Reframed view** enabled, drag the picture to look around, scroll to zoom, and double-click to return to the starting view. Clear the checkbox to see the whole panorama laid flat.

**The exported video always contains the full 360° view.** The speaker button mutes the preview. To export a silent video, choose **No audio** in the export settings.

## Trim a recording or join clips

The timeline at the bottom of the window shows which clips will be exported and in what order.

1. Move the playback cursor to the start of a passage and press **I** to mark it. Move to the end and press **O**. The **←** and **→** keys move the cursor by a tenth of a second.
2. Click **Add to timeline**. Repeat for each passage, including passages from other recordings. To add a whole recording, add it with no marks set.
3. Use the timeline arrows to reorder clips. Double-click a clip to review it.
4. Click **Export** to open the settings. Leave **Join timeline into one video** unchecked for one file per clip, such as `Ride_360_01.mov` and `Ride_360_02.mov`. To combine several clips, check that option. Click **Start export** to begin. The resulting file takes its name from the first recording, for example `Ride_360_montage.mov`.

Export your clips before closing the application. The timeline is cleared when you quit.

## Choose a setting

| What you want to do | Setting |
|---|---|
| Edit in DaVinci Resolve | **ProRes 422 LT** is the default. **ProRes 422 HQ** retains more detail and uses more disk space. |
| Create an MP4 | Choose **H.265** or **H.264**. For the same duration, a lower **Bitrate** gives a smaller file. |
| Keep the horizon level on a ride | The default **FlowState + direction lock** follows the camera through turns and smooths changes in direction. Choose **FlowState** alone to keep a fixed heading as the camera turns. |
| Reduce a double image where the two views meet | If a nearby face or object crosses the seam, try **Close subjects (refined AI flow)** and check the result in the preview. |

**Restore reference settings** restores the reference stabilization and stitching settings. For command-line exports, run `./build/insv360 --help`. Build options, command-line examples, and comparisons with Insta360 Studio are in the [technical reference](TECHNIQUE.md).

## License

insv360 is released under the [MIT License](LICENSE). The bundled [MNN](https://github.com/alibaba/MNN) library in `third_party/MNN` is under the Apache 2.0 License.
