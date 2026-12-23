# Realistic view environment maps

Equirectangular (latitude-longitude) studio panoramas that realistic view reflects on the objects in
the Prepare and Assemble 3D views when Preferences > Graphics > Realistic view > Environment map
picks one (`opengl_realistic_env_map`, default `disable`). See `docs/HLSD/environment-map.md`. The
list shows each `.png` / `.jpg` / `.jpeg` here by file name without its extension, then the user's
own from the `env_maps` folder of the data folder; this README is not listed.

All six are baked by `scripts/bake_realistic_env_maps.py` from three of the Poly Haven CC0 panoramas
EdgeSlicer already ships for the Showcase tab in `resources/showcase/hdri` (their README lists the
same sources, licence and hashes). Nothing was downloaded to make them. Poly Haven assets are CC0 1.0
(public domain, attribution not required; https://polyhaven.com/license).

Each map is a 2048 x 1024 baseline JPEG (quality 85, 4:2:0, no metadata), with world +Z (the zenith)
at the top row and flipped left to right for the Phong shader's longitude. Light and Dark share the
part above the horizon (lamps and windows clip to white in both); below it Light lifts the floor to
a pale studio floor (mean about 0.55 over the whole image) and Dark keeps it dark (about 0.22). Only
15 % of the panorama's colour is kept, so the reflection does not tint the models. The script's
docstring has the details.

| File | Source `.hdr` (in `resources/showcase/hdri`) | Source page | Licence | Bytes | SHA-256 |
|---|---|---|---|---|---|
| `Loft Studio Dark.jpg` | `photo_studio_loft_hall_2k.hdr` | https://polyhaven.com/a/photo_studio_loft_hall | CC0 1.0 | 63,762 | `bcf2da4af06a270f182572a2ce036089c88395c36e28edb2076502e592ba9aef` |
| `Loft Studio Light.jpg` | `photo_studio_loft_hall_2k.hdr` | https://polyhaven.com/a/photo_studio_loft_hall | CC0 1.0 | 58,762 | `22f53e070bd88aec6c79bce9eea83065f53d100b969909ff9bd1512147c4fa4a` |
| `Softbox Studio Dark.jpg` | `studio_small_09_2k.hdr` | https://polyhaven.com/a/studio_small_09 | CC0 1.0 | 45,915 | `734d14bf8d09b1b2d36bc9b68e6ae1476d57287720d8e4b07697b9336c51df46` |
| `Softbox Studio Light.jpg` | `studio_small_09_2k.hdr` | https://polyhaven.com/a/studio_small_09 | CC0 1.0 | 47,705 | `9e06f04f2e315c38de5b275c7d30c02f43e568938cb8a0afc564497650b74a3e` |
| `Workshop Window Dark.jpg` | `artist_workshop_2k.hdr` | https://polyhaven.com/a/artist_workshop | CC0 1.0 | 63,744 | `3bfe4465cb3520be182fa71750b4801d95ef6d0a9229a5239620bd11399c5903` |
| `Workshop Window Light.jpg` | `artist_workshop_2k.hdr` | https://polyhaven.com/a/artist_workshop | CC0 1.0 | 62,818 | `e950ed5813430ebd91672010fc1d93b61efc85484668fe285ccc152b8e6c4c2c` |

About 343 KB in all (342,706 bytes, six files).

## Regenerating

From the repository root (Python 3.8+ with numpy, scipy and Pillow; the script checks each source's
SHA-256 against the Showcase README's before baking, and writes both variants of a source):

    python scripts/bake_realistic_env_maps.py resources/showcase/hdri/photo_studio_loft_hall_2k.hdr
    python scripts/bake_realistic_env_maps.py resources/showcase/hdri/studio_small_09_2k.hdr
    python scripts/bake_realistic_env_maps.py resources/showcase/hdri/artist_workshop_2k.hdr

or all three at once with `python scripts/bake_realistic_env_maps.py --all`. The hashes above were
made with Python 3.13.1, numpy 2.5.2, scipy 1.18.1 and Pillow 12.2.0 (on Windows); another JPEG
encoder version may write different bytes for the same pixels. Running the script twice gave the
same bytes.
