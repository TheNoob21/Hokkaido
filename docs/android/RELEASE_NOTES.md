# Hokkaido 0.8.1

A fix update to 0.8.0: smoother Pokémon Pokopia shadows on the Hokkaido engine, frontends such as ES-DE start Banana Native games on Banana Native, community fixes for the driver picker and the window filter, and more emulation fixes from Lichii.

Tested on a Samsung Galaxy S26 (Exynos 2600, Xclipse 960, 12 GB) with the custom RADV driver, on Android 17.

**Updating:** install the APK over 0.8.0 or any older version. Your games, saves, settings and Banana Native packs stay, and nothing needs preparing again. Banana Native is still v0.3.55-preview; see the [0.8.0 release](https://github.com/pavelgajdo/Hokkaido/releases/tag/android-0.8.0) for everything it brought.

## Fixes

- **Pokémon Pokopia's distant shadows** (Hokkaido engine) no longer flicker, and shadow casters are no longer spiky or missing. Without extended dynamic state (the Android default), a draw that changed only its vertex stride kept the stride of the draw before it, so some meshes in the shadow pass were drawn as huge triangles (Lichii #2754).
- **Frontends start Banana Native games on Banana Native.** ES-DE and other frontends pass Hokkaido a link from their own file provider, which Banana Native can't read, so such a start fell back to the Hokkaido engine even for a game set to Banana Native. Hokkaido now starts the same game from its own game list on the chosen engine (issue #47).
- **GPU driver picker:** the checked entry is the driver that is actually saved, so you can always pick another one; before, a driver copied to another folder, or a missing one, could leave the wrong entry checked and the picker unable to change it. Thanks to TheNoob21 (#50).
- **Window adapting filter:** each filter name now selects that filter; from MMPX on, every choice picked the filter after the one shown. Thanks to TheNoob21 (#49).

## Hokkaido engine: emulation fixes

- **Mesh emulation** (Ocarina of Time on Xclipse): a mesh draw's buffers are kept until the draw is recorded, so they can no longer be handed to another upload or freed while the draw still needs them; and a run of uploads past the staging cap no longer waits for the GPU once per upload. Thanks to TheNoob21 (#52).
- **Mesh fallback and native mesh shaders:** the task buffer's counter no longer wraps around and hands out blocks already in use, and out-of-range mesh workgroups and primitives are clamped or culled instead of reaching the GPU (Lichii #2777, #2823).
- **Shaders:** a constant bitfield insert no longer changes bits outside its field, and a full-width insert no longer fails the whole shader and drops its draws. Thanks to TheNoob21 (#51). Yoshi and the Mysterious Book: a predicated call no longer makes the shader capture run past the shader and refuse it, which skipped draws (Lichii #2650). Strongly ordered image loads and stores are now supported (Lichii #2651), and a failed compute shader capture is refused instead of used (Lichii #2722).
- **Crash fixes:**
  - The query cache no longer lets the fence thread follow memory the recorder has moved (Lichii #2627).
  - A late syncpoint signal can no longer reach a closed GPU control device's waits (Lichii #2621).
  - A cancelled syncpoint action finishes before its slot is reused (Lichii #2746).
- **Fewer GPU barriers** when copying command lists the GPU wrote: one pair per batch instead of two per page (Lichii #2797).

## For contributors

- Banana Native's repository moved to https://git.eden-emu.dev/Wick3dPhant0m/BananaNative with its new lead maintainer; the pinned release, the sync script and the build use the new address (the APK is the same).

## Known issues

- **Banana Native needs a custom RADV driver on Xclipse phones.** Samsung's own driver has no placed memory maps, so a Banana Native game shows a black screen with sound there.
- **Banana Native v0.3.55-preview is a preview build.** Fast Fusion, Orbitals and Kirby and the Forgotten Land are experimental there. For Fast Fusion, choose Engine › Banana Native (experimental) and use Game properties › Build all shaders now before playing, or text and menus show as purple boxes.
- **Ocarina of Time on Banana Native:** on 12 GB phones it uses most of the memory; some distant textures can show pink. In the Great Deku Tree, the pillars a switch should move were reported not to move (issue #28).
- **On the Hokkaido engine:** Fast Fusion runs very slowly (use Banana Native); Pokémon Pokopia runs slower than in earlier versions on the Galaxy S26; Ocarina of Time can stay on a black screen after its intro movie on some Snapdragon phones (issue #12).
- **Frame skip** can make objects or effects disappear in some games (issue #45).
- **Vulkan 1.3 is required.** Phones whose stock driver reports an older version need a newer driver (for example Turnip on Adreno).
- Microphone input is not supported on Android.

## For testers

- Install the APK, add your games folder, and set up keys and firmware as usual. None are included.
- **Hokkaido engine:** Handheld mode, NCE CPU backend, 0.5x resolution, and a custom RADV driver on Xclipse GPUs.
- **Banana Native engine:** a custom RADV driver on Xclipse GPUs, Prepare on the charger, and Build all shaders now for games that build their shaders while you play.
- Report problems at https://github.com/pavelgajdo/Hokkaido/issues with your phone, driver, the engine and the log: `eden_log.txt` for Hokkaido, or the game's newest log from `Android/data/dev.lichii.android/files/logs/` for Banana Native.

## Thanks

TheNoob21 for pull requests #49 to #52. The Lichii contributors whose fixes are ported here: Zortos, Daniel Jesús Martín Flores, airgapkiddie and RomainROCH. Banana Native is by moceure and its contributors (MIT licence), led since 30 November by Wick3dPhant0m, and based on [nxnative](https://github.com/seedds/nxnative) by seedds. Its frame generation uses Lossless Scaling's LSFG through Eden's port (GPL-3.0).
