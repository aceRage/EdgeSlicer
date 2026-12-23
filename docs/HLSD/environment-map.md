# Environment map — High Level Design

## Purpose and scope

An environment map is an equirectangular (latitude-longitude) image that realistic view reflects on the objects
drawn in the 3D view. The environment is fixed in the world, not to the camera, so the reflections move across a
surface as the camera turns and show its curvature and finish. The map replaces the built-in window reflection of
the Phong shader; it is a view effect only and changes neither the model, the slice, the project file nor
thumbnails.

The feature needs realistic view and Phong shading. It draws on Prepare and Assemble, not on Preview toolpaths
and not under the Showcase tab's own image-based lighting.

## Preference and image files

The whole feature has one global preference, `SETTING_OPENGL_REALISTIC_ENV_MAP` (`opengl_realistic_env_map`), in
the application configuration's `app` section. Its value is either `"disable"`
(`SETTING_OPENGL_REALISTIC_ENV_MAP_DISABLED`, the default when nothing is stored) or the file name of an
environment map. In Preferences > Graphics > Realistic view it is the single "Environment map" drop-down:
"Disabled" first, then the maps. Each map's entry in the list shows its image. The row is disabled while Phong
shading is off, since the shader cannot show the map without it. A change dirties the current canvas at once.

The choices come from `realistic_env_map_files()`, which lists the regular files with a `.png`, `.jpg` or `.jpeg`
extension in any case, directly in two folders: first the maps shipped in `resources_dir()/env_maps`, then the
user's own in `data_dir()/env_maps`, each sorted by file name. The app creates the user's folder empty at
startup. A user's map with the file name of a shipped one takes its place in the list. Each map is stored by
file name and shown without its extension. The Preferences dialog rebuilds the list each time it opens, so a
file copied into the folder appears the next time Preferences is opened.

EdgeSlicer ships six maps, 2048 x 1024 baseline JPEGs: Loft Studio, Softbox Studio and Workshop Window, each
Light (a pale floor) and Dark (a dark floor). `scripts/bake_realistic_env_maps.py` bakes them from three of the
CC0 Poly Haven panoramas the Showcase tab already ships in `resources/showcase/hdri`; Light and Dark differ only
in how the floor below the horizon is tone mapped. `resources/env_maps/README.md` lists each file's source,
licence, size and SHA-256 and the command that regenerates it. The baker flips each panorama left to right,
since the shader's longitude runs the other way from the Poly Haven convention (see "Rendering").

A stored file name that is no longer in the folder resolves to the first map, as the Preferences drop-down also
shows. If there are no maps at all, nothing is reflected. `Plater::get_realistic_env_map_id()` logs a warning
when it substitutes the first map and an error when loading fails.

## Texture lifetime

One GL texture belongs to `Plater`, so every canvas shares the same map. `Plater::get_realistic_env_map_id()` is
called from rendering code with the GL context current:

- While the stored setting is unchanged it reuses the texture, or the recorded failure.
- When the setting changes, it deletes the texture and resolves the new setting against `realistic_env_map_files()`.
- It returns 0 when the setting is `"disable"`.
- It loads the file with Showcase's `showcase_load_rgba_file()` (wxImage, PNG and JPEG) and uploads it with
  `showcase_upload_texture()`. That is the same decoder and 2D upload the Showcase tab already uses; this
  feature does not add a second image loader. Showcase cube-map atlases stay on the Showcase tab: they are a
  different layout from the equirectangular panoramas the Phong shader samples.
- An image with a side longer than 4096 px, or `GL_MAX_TEXTURE_SIZE` if that is lower, is scaled down before
  the upload.
- On success it binds the texture and sets wrap S to `GL_REPEAT` and wrap T to `GL_CLAMP_TO_EDGE`.

A failed load is logged and returns 0, which leaves the normal Phong lighting in place.

## Rendering

`GLCanvas3D::_render_objects()` uses the environment map only when realistic view is on, the active shader is
`phong`, the canvas is Prepare or Assemble, and the preference is not disabled. Edge parks the cut-gizmo
samplers on units 3 and 4 and the shadow map on unit 5, so the environment map binds on texture unit 6. The
shader receives `env_view_to_world` (the transpose of the camera view rotation) and `env_ortho`.

The Phong fragment shaders map the reflected world direction to the equirectangular image with world `+Z` at
the top row (u = 0.5 + atan2(y, x) / 2 pi, v = acos(z) / pi), handle the longitude seam with explicit gradients,
and weight the sample with a Fresnel share. A Poly Haven panorama (u = 0.5 - atan2(y, x) / 2 pi) shows mirrored
unless it is flipped left to right first, as the shipped maps are.

## Diagnostics and limits

The feature needs realistic view with Phong shading; smooth normals look best. Only one map can be active at a
time, shared by all canvases. Edge's MCP `settings_*` tools do not reach app preferences, so switching the map
from MCP is a GUI Preferences action (or `widget_set` on that drop-down).
