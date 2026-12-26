# Wyvern

Experimental Vulkan renderer for Minecraft Bedrock on Android (arm64, LeviLauncher).
Wyvern takes the frames the game would draw with OpenGL ES and draws them with Vulkan instead,
with an FPS overlay, frame-time logs, render scale and a safe mode that falls back to OpenGL.

Made by **Mayer** ([M-yer](https://github.com/M-yer)). Open source under **GPL-3.0** with an
attribution term: see [NOTICE.md](NOTICE.md) and [LICENSE](LICENSE).

## Install

In LeviLauncher, add the package `github.com/M-yer/wyvern-mod`, or download `Wyvern.mcmod` from
[Releases](https://github.com/M-yer/wyvern-mod/releases) and add it under Mods.
Test builds are marked as pre-releases. Supported game: 1.26.70 / 1.26.71.

More: https://projects.1mayer.com/minecraft/wyvern

## Language

The Mod Menu follows the Android system language: Simplified Chinese on Chinese locales and
English otherwise. `WYVERN_UI_LANG` (`zh` / `en`) overrides the detection; the host tests use it.

## Build from source

Needs the Android NDK r28c, CMake 3.22+, Ninja and Python 3. The first build downloads its
dependencies (preloader-android, glslang, fmt, nlohmann_json and a few more).

    NDK=/path/to/android-ndk-r28c bash scripts/build.sh   # -> release/Wyvern-*.levipack
    bash scripts/test.sh                                   # host tests

Rename the `.levipack` to `.mcmod` to import it in LeviLauncher.

## Licence and credit

GPL-3.0-only. If you share Wyvern or anything based on it, you must publish your source under the
same licence and keep the notice "Based on Wyvern by Mayer" visible in your mod's description and
in its settings/about page (GPL-3.0 section 7(b), full wording in [NOTICE.md](NOTICE.md)).
