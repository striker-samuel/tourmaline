# KTX2 texture tilesets

Keep editable images in the project. Build the material textures with the importer first,
then run the following command on a folder of KTX2 textures.

```sh
python tools/texture_tileset.py content/models/Island
```

The command stages and atomically replaces `content/models/Island/Island.tileset`.
It preserves each mip chain, including custom alpha coverage. It accepts native 2D
RGBA8 sRGB and UNORM KTX2 files with raw or Zstandard payloads. Normal maps, masks
and other numerical inputs need linear transfer. Keep sources and their generated
KTX2 siblings up to date. A missing, corrupt or stale collection falls back to the
ordinary importer. Direct KTX2 URIs can also resolve from the collection alone.

The source importer uses the folder name and relative KTX2 basename for lookup.
An existing material keeps its original image identity. A successful lookup
bypasses reading the PNG or JPEG. The cooker still emits the normal texture records
for the runtime mip streamer. No additional collection reader runs in the game.

## Storage and previews

A 32-byte little-endian header holds the eight-byte signature `TMTILE01`, record
count, directory byte size, directory CRC32, a reserved zero and a 64-bit directory
offset. The directory is last. Payloads start at 16-byte boundaries. Equal KTX2
files share one payload. Each directory record stores two 16-bit lengths for name
and mip count, 32-bit file size, 64-bit payload offset, 32-bit file CRC32, UTF-8
basename and a CRC32 per compressed mip, largest first.

The editor reads the KTX2 header, level index, format descriptor and one mip for
a thumbnail. This avoids decompressing a 4K source for a 128-pixel preview.
The Assets panel groups converted sidecars with their images. Search for
`.ktx2` to see the individual files. For a local byte and pixel comparison run
`TextureTilesetTests content/models/Island` with the original KTX2 files present.

## Building an atlas

Use `python tools/tile_atlas.py kit.json content/kit` with Pillow and the KTX
Software CLI on PATH. Use a dedicated output folder. The tool writes
`kit.tileset` and `kit.atlas.json`. This replaces the folder collection.
Use the following recipe for two 512-pixel tiles.

```json
{
  "size": [512, 512], "columns": 2, "gutter": 8,
  "layers": {
    "color": {"file": "paint.ktx2"},
    "orm": {"file": "orm.ktx2", "divisor": 2, "filter": "linear-data"}
  },
  "tiles": [
    {"name": "frame", "files": {"color": "a.png", "orm": "a_orm.png"}},
    {"name": "sill", "files": {"color": "b.png", "orm": "b_orm.png"}}
  ]
}
```

Atlas layers are lossless Zstd KTX2. The offline tool extrudes edges and stops
at the last mip that preserves an aligned gutter. Split repeating faces before
mapping local UVs with `tile_atlas.uv`. Use individual KTX2 chains for repeating
terrain materials or cutout foliage needing custom alpha mips. Editable terrain
height and channel paint sources have their own save and undo format.
