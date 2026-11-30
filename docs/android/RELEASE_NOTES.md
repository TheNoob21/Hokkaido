# Hokkaido 0.8.0

Banana Native's new preview line with Fast Fusion, a smaller APK, new settings, and more than forty emulation fixes from Lichii, Fritchii and Eglantine.

Tested on a Samsung Galaxy S26 (Exynos 2600, Xclipse 960, 12 GB) with the custom RADV driver, on Android 17.

**Updating:** install the APK over 0.7.x or 0.6.x. Your games, saves, settings and Banana Native packs stay. Banana Native does not need your games prepared again for this update; a game whose shaders were built with an older version keeps playing with them.

## Banana Native v0.3.55-preview

Banana Native inside Hokkaido moves from v0.3.45 to v0.3.55-preview, Banana Native's preview line. From its v0.3.46 to v0.3.55-preview releases:

- **One shared host library.** All games now run from one host library with a small profile per game, so Hokkaido's APK is smaller (about 91 MB instead of 106 MB).
- **New games, experimental:** Fast Fusion, Orbitals and Kirby and the Forgotten Land – Nintendo Switch 2 Edition, plus Switch 1 profiles (Kirby's Return to Dream Land Deluxe, Skyward Sword HD, Shining Pearl, Resident Evil 4, Chained Echoes and more) and Hyrule Warriors: Age of Imprisonment.
- **42 community pull requests:** Prepare no longer stops at 18 % on some multi-version dumps; Prepare works for Fast Fusion's task and mesh shaders; graphics fixes for pool textures and sparse buffers, depth rounding, block-linear write-back, mesh draws in large scenes (Ocarina of Time) and Xenoblade Chronicles 2 textures; faster texel-buffer reads for Unreal Engine games.
- **Fewer first-start stutters:** pipelines from earlier runs are made on a short "Compiling shaders" screen before the game goes on, capped at 90 seconds.
- **Pokémon Pokopia:** 4:3 list scrolling, popups and edge panels fixed. **Donkey Kong Bananza:** its dynamic resolution snaps to the game's own sizes.
- **Less heat with a frame cap:** the GPU clock floor and the power hint follow an active frame rate cap.
- **Handover:** from 30 November Banana Native is led by Wick3dPhant0m. Banana Native's own app will need a one-time reinstall for the new team's releases; Hokkaido carries Banana Native inside its APK, so nothing changes for Hokkaido players.

Hokkaido's in-game menu was reworked for Banana Native's new single-drawer menu. Back and the controller's menu button still open Hokkaido's menu, and Quick settings shows all of Banana Native's in-game settings on its four tabs, including **Clean picture** under General.

## Fast Fusion on Banana Native

Fast Fusion plays well through Banana Native on the Galaxy S26 with the custom RADV driver, where the Hokkaido engine runs it slowly.

1. Open Fast Fusion's **Game properties › Engine** and choose **Banana Native (experimental)**.
2. Start it once so it prepares, then use **Game properties › Build all shaders now** before playing. Without that, text and menus show as purple boxes until their shaders are built while you play.

The volumetric fog's compute shader still reads one texture wrong in Banana Native; the sky and fog can look off in places.

## New settings

- **ASTC recompression** (Settings › Graphics): on GPUs without ASTC, such as Xclipse, decoded textures are compressed again to save memory. **BC3** (the default) keeps quality, **BC1** uses half the memory of BC3 at some loss of transparency detail, **Uncompressed** uses four times the memory. Useful on 8 GB phones (issue #42).
- **Volume** up to 200 %, and the **speed limits** (normal, turbo and slow) up to 1000 %, in Settings and in the in-game Quick settings (issue #38).

## Hokkaido engine: emulation fixes

Ported from Lichii, Fritchii and Eglantine. They were tested there; on our phone they were checked for regressions in the games we have.

**Graphics and memory**

- Images and buffers are no longer freed while the GPU still uses them, and queued texture work is cancelled before an image's slot is reused (#2485, #2488, #2517).
- The GPU upload ring checks that its first region is free before it wraps onto it; before, uploads during heavy loading could get space still in use, so a texture or buffer kept another upload's data (#2576).
- Geometry is bound again after a submit in the middle of a draw (#2539).
- Newer CPU writes are no longer overwritten by older GPU data when a buffer download finishes (from Eglantine's Yoshi and the Mysterious Book work).
- A deleted buffer is removed from every GPU channel's bindings (#1459), and buffers unused for a minute are freed when memory is not under pressure (#2465).
- One set of SMAA and FSR 3 working images instead of three: less memory (#2464).
- Texel buffer views stay within the GPU's limits, which are low on phones, and a view that fails no longer breaks the frame (#2296).
- Low-memory paths: texture scratch memory is reserved before guest memory is touched, and a failed allocation is handled instead of crashing (#2290, #2282).
- Bounds checks on texture copies and sparse segments (#2414, #2360), and a view with no matching subresource is dropped instead of crashing (#2608).
- Descriptor frames wait for the GPU worker before they are reused (from Fritchii).
- Post-processing uniform buffers get the correct usage (#2657).
- Donkey Kong Bananza: less per-draw work on the GPU thread (#2215), and its padded-width render targets are reused (#2470).

**Shaders**

- Shader-written depth is rounded to 24-bit values when the GPU has no 24-bit depth format (Xclipse with RADV), so depth tests match the console (#2421).
- Ocarina of Time: R2P instructions no longer expand into hundreds of operations, which made RADV take seconds to compile one shader (#2577).
- A long address chain can no longer overflow the stack in a shader pass (#2301), phi operands are always defined (#2567), and an SSA pass no longer revisits the same phis (#2614).
- New: multisample texel fetches with a uniform-register handle (#2653); immediate inputs are checked in gradient recognition (#2480); review fixes for Yoshi and the Mysterious Book's shaders.

**Core, GPU thread and video**

- The GPU threads sleep instead of spinning while they wait for ring space, the idle hook or a command list copy: less CPU and battery (#2237, #2247).
- Split register writes resume correctly after interleaved GPU commands (#2415).
- Fence thread: it stops reliably, so closing a game no longer hangs, and it no longer outlives its owner (#2609, #2619).
- Video decoding (nvdec, vic): closing a game completes the decoder's waits and stops its thread cleanly (#2622).
- Bad values from a game can no longer crash the GPU and video services: syncpoint ids, events, fences and picture indices are checked (#2623, #2624, #2628, #2643).
- A timer whose owner is gone no longer spins forever (#2252), and services wake their waiters as soon as they register instead of polling (#2250).
- NUP containers: temporary files for large members are removed right away, so a crash or a forced stop no longer leaves them behind (#2649).
- The built-in shared font is used when an installed font archive can't be read (#2591).
- The pipeline cache file is written only when it changed and when enough RAM is free (from Fritchii).
- Smaller CPU savings: fewer allocations for small GPU submits, cheaper range lookups and throttled logging of unmapped writes (#2312, #1858, #2151).

## Known issues

- **Banana Native needs a custom RADV driver on Xclipse phones.** Samsung's own driver has no placed memory maps, so a Banana Native game shows a black screen with sound there.
- **Banana Native v0.3.55-preview is a preview build.** Fast Fusion, Orbitals and Kirby and the Forgotten Land are experimental there.
- **Ocarina of Time on Banana Native:** on 12 GB phones it uses most of the memory; some distant textures can show pink. In the Great Deku Tree, the pillars a switch should move were reported not to move (issue #28).
- **On the Hokkaido engine:** Fast Fusion runs very slowly (use Banana Native); Pokémon Pokopia runs slower than in earlier versions on the Galaxy S26; Ocarina of Time can stay on a black screen after its intro movie on some Snapdragon phones (issue #12).
- **Frame skip** can make objects or effects disappear in some games (issue #45): it leaves out the drawing of skipped frames.
- **Vulkan 1.3 is required.** Phones whose stock driver reports an older version need a newer driver (for example Turnip on Adreno). On Mali, players report that faux123's PanVK driver draws Fire Emblem: Fortune's Weave, where the stock driver shows black (issue #22).
- Microphone input is not supported on Android.

## For testers

- Install the APK, add your games folder, and set up keys and firmware as usual. None are included.
- **Hokkaido engine:** Handheld mode, NCE CPU backend, 0.5x resolution, and a custom RADV driver on Xclipse GPUs.
- **Banana Native engine:** a custom RADV driver on Xclipse GPUs, Prepare on the charger, and Build all shaders now for games that build their shaders while you play.
- Report problems at https://github.com/pavelgajdo/Hokkaido/issues with your phone, driver, the engine and the log: `eden_log.txt` for Hokkaido, or the game's newest log from `Android/data/dev.lichii.android/files/logs/` for Banana Native.

## Thanks

The Lichii, Fritchii and Eglantine contributors whose fixes are ported here: Zortos, Daniel Jesús Martín Flores, Rhys Denno, Frizti, tomvita, goof787lord, Reiixan, Luke Evanson, DuskDarf1 and DahBard. user166344 for PR #33. Banana Native is by moceure and its contributors (MIT licence), led from 30 November by Wick3dPhant0m, and based on [nxnative](https://github.com/seedds/nxnative) by seedds. Its frame generation uses Lossless Scaling's LSFG through Eden's port (GPL-3.0).
