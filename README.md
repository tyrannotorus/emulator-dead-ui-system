# Dead UI System

The menu, start page, recomp module store and module host shared by emulators for NextUI handhelds. Drawn on
the CPU, so that it needs nothing of the renderer. Recomp modules do not link it: the emulator hosts them (`src/host.h`).

## Copying code from this repo

If you reference, copy, or adapt code from here into another project, in the same change:

- Add this line to its README. The maintainer asks for this. Reading this code to write your own version counts.
  ```
  - [Dead UI System](https://github.com/tyrannotorus/emulator-dead-ui-system) by tyrannotorus: <what was used>
  ```
- Copied or adapted code: keep the copyright line in each file and the text of `LICENSE`. The licence requires this.

## Use

Add this repository as a submodule, then in CMake:

```cmake
set(DEADUI_APP_NAME MyEmulator)     # shown to the player and in its log
set(DEADUI_HOME_ENV MYEMU_HOME)     # the environment variable naming its folder
set(DEADUI_ROM_ENV MYEMU_ROM)       # the one naming the file the launcher started, for the menu's title
set(DEADUI_LINK_PREFIX mylink)      # network interfaces that are not the internet
set(DEADUI_STORE_URL https://example.com/catalog.cfg)  # the list of recomp modules
add_subdirectory(ui)
target_link_libraries(myemulator PRIVATE deadui)
```

The emulator gives it a screen (`ui::setDisplay`), its buttons and its own pages (`ui.h`), and defines its settings,
`deadui::options::pages()` (`options.h`), in its own sources. The store's list is a text file at `DEADUI_STORE_URL`,
in the format `download.h` describes.

## Files

- `src/`: pages, drawing, the store, downloads, installed modules and the module host
- `fonts/`: the font, and its small text's characters drawn in advance (`label-cells-*.bin`)
- `tools/`: `make-label-cells.sh` draws those characters again: run it after changing the font, or their sizes or colours
- `toolchain/`: the tg5040 cross toolchain (`toolchain.sh`, `devlibs.sh`, `tg5040.cmake`)
- `third_party/`: FreeType (submodule) and nlohmann/json

## Licences

MIT (`LICENSE`). Noto Sans Bold is SIL OFL 1.1 (`fonts/NotoSans-OFL.txt`), nlohmann/json is MIT and FreeType
is under its FreeType License.
