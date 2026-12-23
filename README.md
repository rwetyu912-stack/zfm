# zfm

> **Status: Pre-alpha** — masih tahap pengembangan awal, fitur dan perilaku bisa berubah.

File manager GUI untuk Linux, ditulis pakai **Zig** + GTK4 (C shim tipis untuk binding GTK, logika file system dan state di Zig). Tema night zen, native Wayland.

## Build & Install

```fish
cd ~/zfm
zig build install -Doptimize=ReleaseSafe --prefix ~/.local
```

Jalanin:

```fish
zfm                 # buka current directory
zfm ~/Downloads     # buka folder tertentu
```

## Fitur

- Sidebar places (Home, Documents, Downloads, Pictures, Videos, Music, Desktop, Filesystem)
- Navigasi history (back/forward/up/home), path entry (`Ctrl+L`)
- Filter live di search box, toggle hidden files
- Double click / Enter buka folder atau file (teks pakai `foot -e micro`, lainnya `xdg-open`)
- Folder baru, file baru, rename, copy/cut/paste (rekursif untuk folder), buang ke trash
- Buka terminal (`foot`) di folder aktif
- Sorting folder dulu lalu nama (case-insensitive), tampilan ukuran + waktu modifikasi

## Keybind

| Tombol | Aksi |
| --- | --- |
| `Alt+Left` / `Alt+Right` | Back / forward |
| `Alt+Up` / `Backspace` | Folder atas |
| `Ctrl+L` | Fokus ke path entry |
| `Ctrl+H` | Toggle hidden files |
| `Ctrl+R` | Refresh |
| `Ctrl+C` / `Ctrl+X` / `Ctrl+V` | Copy / cut / paste |
| `Ctrl+Shift+N` / `Ctrl+N` | Folder baru / file baru |
| `F2` | Rename |
| `Delete` | Buang ke trash |
| `Enter` | Buka item terpilih |
| `Esc` | Balik fokus ke list |
