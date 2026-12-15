<div align="center">

<img src="docs/media/mako.png" width="96" alt="">

# Mako

**A fast, keyboard-first fork of GNOME Files (Nautilus).**<br>
Split panes with tabs, Miller columns, multi-file Quick Look, ratings and tags.

### [🌐 Product page](https://tommkotzu.github.io/mako/)

<br>

[![Website](https://img.shields.io/badge/website-mako-2a55b0?style=for-the-badge&logo=googlechrome&logoColor=white)](https://tommkotzu.github.io/mako/) [![Download](https://img.shields.io/badge/download-latest%20release-3584e4?style=for-the-badge&logo=github)](https://github.com/tommkotzu/mako/releases/latest) [![Flatpak](https://img.shields.io/badge/flatpak-any%20distro-4a90d9?style=for-the-badge&logo=flatpak&logoColor=white)](https://tommkotzu.github.io/mako-flatpak/mako.flatpakref) [![Theme editor](https://img.shields.io/badge/theme-editor-9141ac?style=for-the-badge&logo=css&logoColor=white)](https://tommkotzu.github.io/mako/theme/)

[![Downloads](https://img.shields.io/github/downloads/tommkotzu/mako/total?color=3584e4)](https://github.com/tommkotzu/mako/releases) [![Stars](https://img.shields.io/github/stars/tommkotzu/mako?color=e5a50a&logo=github)](https://github.com/tommkotzu/mako/stargazers) [![Based on Nautilus 50.5](https://img.shields.io/badge/based%20on-Nautilus%2050.5-4a86cf?logo=gnome&logoColor=white)](https://gitlab.gnome.org/GNOME/nautilus) [![GTK 4](https://img.shields.io/badge/GTK%204-libadwaita-62a0ea?logo=gtk&logoColor=white)](https://gtk.org) [![Ubuntu](https://img.shields.io/badge/Ubuntu-26.04-e95420?logo=ubuntu&logoColor=white)](#install) [![Arch](https://img.shields.io/badge/Arch-PKGBUILD-1793d1?logo=archlinux&logoColor=white)](#install) [![NixOS](https://img.shields.io/badge/NixOS-flake-5277c3?logo=nixos&logoColor=white)](#install) [![License: GPL-3.0](https://img.shields.io/github/license/tommkotzu/mako?color=blue)](LICENSE) [![Discussions](https://img.shields.io/badge/discussions-ask%20here-0969da?logo=github)](https://github.com/tommkotzu/mako/discussions)

</div>

https://github.com/user-attachments/assets/1a1a578e-7426-485a-a1e6-026c1ab35ce3

> Mako is a personal fork, not made or supported by the GNOME project.
> Please report problems in [Discussions](https://github.com/tommkotzu/mako/discussions), not to GNOME.

## Highlights

| | |
|---|---|
| **Four views** | List, tree, Miller columns and grid: `Alt+1` … `Alt+4` |
| **Tiles** | Split the window into panes, each with its own tabs: `F3` |
| **Quick Look** | `Space` previews many files at once, plus video, PDF, EPUB, text, HEIC, camera raw and Apple formats |
| **Inspector** | Preview, rating, tags and details, dockable on any side: `Alt+E` |
| **Ratings and tags** | Stored on the files, compatible with Dolphin |
| **Jump to** | `Ctrl+E`: any folder, file, command or setting by name |
| **Commands** | `F1`: every command and its key, all keys changeable |
| **LocalSend** | Send files to phones and computers nearby, no cloud or cable: drop them on a device in the LocalSend place in the sidebar, or right-click → LocalSend… Pick several devices to send to all at once. The other device needs the free [LocalSend](https://localsend.org) app open; to receive on this computer too, install LocalSend here and Mako starts it in the background |
| **Picture and video tools** | Right-click → Convert To, Resize Image and Rotate (turned in place, phone videos without re-encoding). Uses FFmpeg, ImageMagick and LibreOffice when installed |
| **Only what you want** | Preferences → Features turns off LocalSend, the picture tools, ratings, tags, comments, folder colours or the built-in Quick Look for a leaner Mako |
| **Look** | 14 colour themes, or make your own in the [online theme editor](https://tommkotzu.github.io/mako/theme/) and add it with Preferences → Appearance → Import Theme; folder colours, see-through window |

## Install

| | |
|---|---|
| **Ubuntu 26.04** | `.deb` from the [latest release](https://github.com/tommkotzu/mako/releases/latest): `sudo apt install ./mako_*_amd64.deb` (updates come through apt) |
| **Any distro** | Open [mako.flatpakref](https://tommkotzu.github.io/mako-flatpak/mako.flatpakref) in GNOME Software or Discover, or `flatpak install --user https://tommkotzu.github.io/mako-flatpak/mako.flatpakref` |
| **Arch** | Clone this repo, then `cd packaging/aur/mako-files-git && makepkg -si`; starts with `mako-files` |
| **NixOS** | `nix run github:tommkotzu/mako`, modules below |

Mako installs next to the regular Files app and doesn't replace it.
If you installed the 0.1.8 Flatpak, remove it first: `flatpak uninstall org.gnome.Nautilus.Devel`.

<br>

<details>
<summary><b>Build from source</b></summary>

You need the build dependencies of Nautilus 50, with **GTK 4.22** and
**libadwaita 1.9** or newer. On Debian or Ubuntu,
`sudo apt build-dep nautilus` gets most of them, plus `blueprint-compiler`
and `gettext`.

```sh
git clone https://github.com/tommkotzu/mako.git
cd mako
meson setup _build --buildtype=debugoptimized --prefix="$HOME/.local/nautilus-ff"
ninja -C _build
meson install -C _build
```

The app id is `org.gnome.Nautilus.Devel`, so it installs next to the
regular Files app without replacing it. The program in that prefix is still
called `nautilus`, so typing `nautilus` opens GNOME Files, not Mako. Start
Mako with a launcher like this one:

```sh
#!/bin/sh
# ~/.local/bin/mako
P="$HOME/.local/nautilus-ff"
export GSETTINGS_SCHEMA_DIR="$P/share/glib-2.0/schemas"
export XDG_DATA_DIRS="$P/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
export LD_LIBRARY_PATH="$P/lib/x86_64-linux-gnu:$LD_LIBRARY_PATH"
exec "$P/bin/nautilus" "$@"
```

To make it your default file manager:

```sh
xdg-mime default org.gnome.Nautilus.Devel.desktop inode/directory
```

Undo it with `xdg-mime default org.gnome.Nautilus.desktop inode/directory`.

To make Mako the open/save dialog for other apps (browsers, Flatpaks and
anything else that uses the desktop portal), run
`tools/file-chooser.sh install`. `tools/file-chooser.sh uninstall` brings
back GNOME's dialog.

</details>

<br>

<details>
<summary><b>NixOS and Home Manager</b></summary>

The repository is a flake. It is new and has not been built on NixOS yet,
so please open an issue if something fails. Try it without installing:

```sh
nix run github:tommkotzu/mako
```

Add it to your flake inputs:

```nix
inputs.mako.url = "github:tommkotzu/mako";
```

The option is `programs.mako-files`, because `mako` is already the name of
a notification daemon in nixpkgs and Home Manager.

**NixOS** (system-wide):

```nix
{ inputs, ... }: {
  imports = [ inputs.mako.nixosModules.default ];

  programs.mako-files = {
    enable = true;
    defaultFileManager = true; # open folders with Mako
    fileChooser = true;        # Mako as the open/save dialog for other apps
    settings = {               # defaults; users can still change them
      folder-color-scheme = "vibrant";
      bottom-bar = true;
    };
  };
}
```

**Home Manager** (per user):

```nix
{ inputs, ... }: {
  imports = [ inputs.mako.homeManagerModules.default ];

  programs.mako-files = {
    enable = true;
    defaultFileManager = true;
    fileChooser = true;
    settings = {
      folder-color-scheme = "vibrant";
      inspector-side = "right";
      sidebar-hidden-places = [ "music" ];
    };
    bookmarks = [ "file:///home/me/Projects Projects" ]; # optional; makes the bookmarks read-only
  };
}
```

`settings` takes any key from
[`data/org.gnome.nautilus.flier.gschema.xml`](data/org.gnome.nautilus.flier.gschema.xml).
The flake also has `packages.<system>.default` (`mako-files`),
`overlays.default` and a `devShells.default` for hacking on Mako.

</details>

<br>

## Tiles and tabs

![Splitting into tiles with tabs](docs/media/tiles.gif)

## Miller columns

![Miller columns, walked with the arrow keys](docs/media/columns.gif)

## Quick Look

![Quick Look on several photos](docs/media/quicklook.gif)

Quick Look opens photos (JPEG, PNG, WebP, HEIC, AVIF, JPEG XL, TIFF, SVG
and more), camera raw files (DNG, CR2, CR3, NEF, ARW, RAF, ORF, RW2…),
Keynote, Pages and Numbers documents, macOS icons (.icns), video and
audio, PDF, EPUB, text and property lists, binary ones included. Mako
also adds thumbnails for raw, iWork and .icns files. Every decoder comes
with the package, so nothing extra needs installing.

## Sidebar

![Sidebar groups, colors and order from the right-click menus](docs/media/sidebar.gif)

## Keyboard

Every common command sits on the left side of the keyboard, so one hand
stays on the mouse: `Alt` + WASD moves, `Alt` + a letter toggles panels,
`Shift` gives the stronger version. GNOME's own keys keep working.
See the **[keyboard map](https://tommkotzu.github.io/mako/keymap/)**.

<img width="1617" height="696" alt="Keyboard map" src="https://github.com/user-attachments/assets/e41ff420-1ab8-441e-a659-9fc7d8aed9a4" />

## About

Mako is used daily, but it is young. Each feature is its own commit on top
of Nautilus 50.5, so it follows new Nautilus releases. Settings live in
their own schema (`org.gnome.nautilus.flier`) and never touch your normal
Nautilus settings.

Many ideas come from [File Pilot](https://filepilot.tech), a file manager
for Windows. Go support the project.

## License

GPL-3.0-or-later, like Nautilus. See [LICENSE](LICENSE). The icon is the
Files icon of the [Yaru](https://github.com/ubuntu/yaru) theme (CC-BY-SA 4.0).
GNOME's original README is in [README.nautilus.md](README.nautilus.md).
