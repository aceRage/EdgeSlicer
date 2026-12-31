#version 140

// Orca #13704 (realistic view): EdgeSlicer's gouraud shader with per-pixel lighting.

const vec3 ZERO = vec3(0.0, 0.0, 0.0);
//BBS: add grey and orange
//const vec3 GREY = vec3(0.9, 0.9, 0.9);
const vec3 ORANGE = vec3(0.8, 0.4, 0.0);
const vec3 LightRed = vec3(0.78, 0.0, 0.0);
// the color the overhangs are marked with; unset (0) keeps LightRed
uniform vec3 overhang_color;
const vec3 LightBlue = vec3(0.73, 1.0, 1.0);
const float EPSILON = 0.0001;

// Orca #13704: per-pixel (Phong) lighting for the realistic view.
#define INTENSITY_CORRECTION 0.6
#define PHONG_BRIGHTNESS     1.0

// normalized values for (-0.6/1.31, 0.6/1.31, 1./1.31)
const vec3 LIGHT_TOP_DIR = vec3(-0.4574957, 0.4574957, 0.7624929);
#define LIGHT_TOP_DIFFUSE    (0.85 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SPECULAR   (0.35 * INTENSITY_CORRECTION)
#define LIGHT_TOP_SHININESS  32.0

// normalized values for (1./1.43, 0.2/1.43, 1./1.43)
const vec3 LIGHT_FRONT_DIR = vec3(0.6985074, 0.1397015, 0.6985074);
#define LIGHT_FRONT_DIFFUSE  (0.35 * INTENSITY_CORRECTION)
#define LIGHT_FRONT_SPECULAR (0.12 * INTENSITY_CORRECTION)
#define LIGHT_FRONT_SHININESS 16.0

#define INTENSITY_AMBIENT    0.25

struct PrintVolumeDetection
{
	// 0 = rectangle, 1 = circle, 2 = custom, 3 = invalid
	int type;
    // type = 0 (rectangle):
    // x = min.x, y = min.y, z = max.x, w = max.y
    // type = 1 (circle):
    // x = center.x, y = center.y, z = radius
	vec4 xy_data;
    // x = min z, y = max z
	vec2 z_data;
};

struct SlopeDetection
{
    bool actived;
	float normal_z;
    mat3 volume_world_normal_matrix;
};

uniform vec4 uniform_color;
uniform bool use_color_clip_plane;
uniform vec4 uniform_color_clip_plane_1;
uniform vec4 uniform_color_clip_plane_2;
uniform SlopeDetection slope;

// Curved cut sheet (cut gizmo, Surface = Curved). When active the two halves are
// split by a height field z = f(u,v) sampled over the cut plane, not by the flat
// plane itself: curved_sheet_matrix takes a world point into the cut plane's own
// frame, (x,y) are mapped onto [0,1]^2 over +-curved_sheet_half_size and the
// texture holds f in mm along the plane normal. The comparison has to happen per
// FRAGMENT - a per-vertex dot would only bend as finely as the mesh is
// tessellated, which is exactly the flat-looking preview this replaces.
uniform bool  curved_sheet_active;
uniform sampler2D curved_sheet_tex;
uniform mat4  curved_sheet_matrix;
// Phase 2: the sheet's domain is a RECTANGLE fitted to the cut's cross-section,
// so u and v have their own half extent.
uniform vec2  curved_sheet_half_size;
// 0.0: the texture holds f in mm. Otherwise it holds (f/range + 1)/2, which is
// what the GL 2.1 fallback has to do - GL_LUMINANCE is fixed point on [0,1].
uniform float curved_sheet_range;
// DRAWN cut field (cut gizmo, Surface = Draw; 2026-09-12). A ruled strip swept along a
// drawn stroke is NOT a height field over the plane, so curved_sheet_tex above cannot
// describe it - there is no single-valued (u,v) -> z. What there is instead is the
// question the split itself asks: IS THE POINT INSIDE THE CUTTER SOLID. That is baked
// into a 3D SIGN FIELD over the part's bounding box in the cut plane's frame, NEGATIVE
// on the upper half, which is the same convention color_clip_plane already uses.
//
// draw_field_matrix takes a world point into the plane frame; origin and size normalise
// it into the texture's [0,1]^3. The fetch is NEAREST-filtered on the C++ side, because
// interpolating a two-valued sign puts a ragged, camera-dependent band across the
// boundary.
uniform bool      draw_field_active;
uniform sampler3D draw_field_tex;
uniform mat4      draw_field_matrix;
uniform vec3      draw_field_origin;
uniform vec3      draw_field_size;

// Phase 2, side visibility. Per-half alpha for the two colour-clip sides, so a
// half can be shown solid (1.0), ghosted (~0.25) or hidden. A NEGATIVE value
// means hidden: the fragment is discarded outright, which is the only way to see
// through a half rather than through it dimly. Defaults to 1.0/1.0 so every
// other caller of the colour clip - the flat cut, and any future user of it -
// is untouched. (GLSL uniforms cannot carry an initialiser, so the 1.0 default
// is set on the C++ side, in GLVolumeCollection::render.)
uniform float color_clip_side_alpha_1;
uniform float color_clip_side_alpha_2;

uniform PrintVolumeDetection print_volume;

in vec3 clipping_planes_dots;
in float color_clip_plane_dot;

in vec4 world_pos;
in float world_normal_z;
in vec3 eye_normal;
in vec3 eye_position;

out vec4 out_color;

// Orca #14702: depth-based shadow map (object-on-object and self shadows). shadow_intensity == 0
// disables it. The C++ side binds the map on texture unit 5 (units 3 and 4 are the cut gizmo's;
// unit 6 holds the realistic view environment map).
uniform sampler2D shadow_map;
uniform mat4 shadow_light_vp;
uniform float shadow_intensity;
uniform float shadow_map_texel;

// Showcase tab (D14): the key light fixed in the world. The C++ side turns the world direction into
// eye space every frame and sets use_custom_key_light; the editing views leave it false (the GLSL
// default), so their headlight is unchanged.
uniform bool use_custom_key_light;
uniform vec3 custom_key_light_dir;

vec3 key_light_dir()
{
    return use_custom_key_light ? normalize(custom_key_light_dir) : LIGHT_TOP_DIR;
}

// ORCA: realistic view - a studio environment reflected on the objects. env_map is an equirectangular
// (latitude-longitude) image with world +Z at its top row; env_view_to_world turns eye-space directions
// into world ones, so the environment stays fixed in the scene while the camera turns.
uniform sampler2D env_map;
uniform bool use_env_map;
uniform mat3 env_view_to_world;
// An orthographic camera's view rays are parallel, along eye-space +Z, so a flat face reflects one direction.
uniform bool env_ortho;
// Share of the reflection facing the surface and at grazing angles, as glossy plastic.
#define ENV_REFLECTANCE         0.18
#define ENV_REFLECTANCE_GRAZING 0.75
// Widens the footprint the mip level is chosen for, blurring the reflection a little as on a glossy rather
// than a mirror finish.
#define ENV_BLUR                2.0

// Orca #14702: a lighting multiplier in [1 - shadow_intensity, 1]: < 1 where the fragment is
// occluded from the light in the shadow map.
float shadow_shade()
{
    if (shadow_intensity <= 0.0)
        return 1.0;

    vec4 lp = shadow_light_vp * world_pos;
    vec3 proj = lp.xyz / lp.w;
    proj = proj * 0.5 + 0.5;
    if (proj.z > 1.0)
        return 1.0;

    // Slope-scaled depth bias: larger where the surface grazes / faces away from the light. This
    // suppresses self-shadow acne without discarding real shadows cast by other objects onto
    // back-facing surfaces.
    float NdotL = dot(normalize(eye_normal), key_light_dir());
    float bias = mix(0.0004, 0.004, clamp(1.0 - NdotL, 0.0, 1.0));
    // 5x5 PCF: softens shadow edges into a smooth penumbra and blurs residual facet acne.
    float sum = 0.0;
    for (int x = -2; x <= 2; ++x) {
        for (int y = -2; y <= 2; ++y) {
            float closest = texture(shadow_map, proj.xy + vec2(float(x), float(y)) * shadow_map_texel).r;
            sum += (proj.z - bias > closest) ? 1.0 : 0.0;
        }
    }
    return 1.0 - shadow_intensity * (sum / 25.0);
}

float soft_circle(vec2 p, vec2 center, float radius, float blur)
{
    float dist = distance(p, center);
    return 1.0 - smoothstep(radius - blur, radius, dist);
}

// A soft round "window" highlight reflected off the surface.
vec3 compute_window_reflection(vec3 normal, vec3 view_dir)
{
    vec3 light_dir = key_light_dir();
    vec3 reflect_light = normalize(reflect(-light_dir, normal));

    // UV coordinates for the reflection
    vec2 uv = (reflect_light.xy / (1.0 + max(reflect_light.z, 0.3))) * 2.2;

    vec2 grad = fwidth(uv) * 0.8;
    float blur = 0.12 + grad.x * 1.5;

    float window_light = soft_circle(uv, vec2(0.0, 0.0), 0.5, blur);

    float fresnel = pow(1.0 - max(dot(normal, view_dir), 0.0), 1.2);
    float facing = smoothstep(-0.4, 0.6, reflect_light.z);

    float intensity = window_light * (0.15 + 0.15 * fresnel) * facing;
    intensity = clamp(intensity, 0.0, 0.25);

    return vec3(intensity);
}

// rgb = the environment reflected by the surface, a = the share of the light it reflects, which the
// diffuse color gives up.
vec4 env_reflection(vec3 normal, vec3 view_dir)
{
    vec3 r = normalize(env_view_to_world * reflect(-view_dir, normal));
    // atan(0, 0) is undefined: straight up or down, any longitude is the same point of the map.
    float lon = (abs(r.x) + abs(r.y) > 1e-6) ? atan(r.y, r.x) : 0.0;
    vec2 uv = vec2(lon * 0.15915494 + 0.5, acos(clamp(r.z, -1.0, 1.0)) * 0.31830989);
    // The longitude jumps from 1 to 0 at the back of the map; derivatives taken across the jump would pick the
    // smallest mip level and draw a line there. Each one is taken instead of whichever of it and a longitude with
    // its jump on the opposite side changes less. All derivatives are taken before choosing, in uniform control flow.
    float u_alt = fract(uv.x + 0.5);
    vec2 dx = vec2(dFdx(uv.x), dFdx(uv.y));
    vec2 dy = vec2(dFdy(uv.x), dFdy(uv.y));
    float dx_alt = dFdx(u_alt);
    float dy_alt = dFdy(u_alt);
    if (abs(dx_alt) < abs(dx.x)) dx.x = dx_alt;
    if (abs(dy_alt) < abs(dy.x)) dy.x = dy_alt;
    // The map stretches a row toward the poles, where the longitude changes fast yet its texels hardly do.
    float stretch = sqrt(max(1.0 - r.z * r.z, 0.0));
    dx.x *= stretch;
    dy.x *= stretch;
    vec3 env = textureGrad(env_map, uv, dx * ENV_BLUR, dy * ENV_BLUR).rgb;
    // The back of a surface, seen where a mesh is open, reflects as its front does.
    float fresnel = pow(1.0 - min(abs(dot(normal, view_dir)), 1.0), 5.0);
    float k = mix(ENV_REFLECTANCE, ENV_REFLECTANCE_GRAZING, fresnel);
    return vec4(env * k, k);
}

void main()
{
    if (any(lessThan(clipping_planes_dots, ZERO)))
        discard;

    vec4 color;
	if (use_color_clip_plane) {
		float side = color_clip_plane_dot;
		if (draw_field_active) {
			// The DRAWN field wins over the sheet: a cut is Curved or Draw, never both,
			// and giving the newer one precedence means a stale sheet texture left over
			// from a mode switch cannot colour a drawn cut.
			vec3 local = (draw_field_matrix * vec4(world_pos.xyz, 1.0)).xyz;
			vec3 uvw = (local - draw_field_origin) / draw_field_size;
			// Outside the field the part does not exist, so clamping continues the
			// border value rather than snapping back to the flat plane at the box edge.
			float v = texture(draw_field_tex, clamp(uvw, 0.0, 1.0)).r;
			// The GL 2.1 fallback stores 0 for upper and 1 for lower (GL_LUMINANCE is
			// fixed point on [0,1] and cannot hold -1), so the test is against the
			// midpoint and works for both encodings: -1 and 0 are both below 0.5.
			side = v - 0.5;
		}
		else if (curved_sheet_active) {
			vec3 local = (curved_sheet_matrix * vec4(world_pos.xyz, 1.0)).xyz;
			vec2 uv = local.xy / (2.0 * curved_sheet_half_size) + vec2(0.5, 0.5);
			// Outside the sheet's domain the height field is not defined; clamp
			// so the split continues along the border value rather than snapping
			// back to the flat plane at the sheet's edge.
			float h = texture(curved_sheet_tex, clamp(uv, 0.0, 1.0)).r;
			if (curved_sheet_range > 0.0)
				h = (2.0 * h - 1.0) * curved_sheet_range;
			// color_clip_plane points along -normal (see GLVolumeCollection::
			// set_color_clip_plane), so keep the same sign convention here.
			side = h - local.z;
		}
		bool first = side < 0.0;
		// Side visibility. Hidden is a discard, not an alpha of zero: a
		// zero-alpha fragment still writes depth and would keep hiding whatever
		// is behind it, which is the whole point of hiding the near half.
		float side_alpha = first ? color_clip_side_alpha_1 : color_clip_side_alpha_2;
		if (side_alpha < 0.0)
			discard;
		color.rgb = first ? uniform_color_clip_plane_1.rgb : uniform_color_clip_plane_2.rgb;
		color.a = uniform_color.a * side_alpha;
    }
    else
	    color = uniform_color;

    if (slope.actived) {
         if(world_pos.z<0.1&&world_pos.z>-0.1)
         {
                color.rgb = LightBlue;
                color.a = 0.8;
         }
         else if( world_normal_z < slope.normal_z - EPSILON)
         {
                vec3 mark = dot(overhang_color, overhang_color) > 0.0 ? overhang_color : LightRed;
                color.rgb = color.rgb * 0.5 + mark * 0.5;
                color.a = 0.8;
         }
    }
    // if the fragment is outside the print volume -> use darker color
	vec3 pv_check_min = ZERO;
	vec3 pv_check_max = ZERO;
    if (print_volume.type == 0) {
		// rectangle
		pv_check_min = world_pos.xyz - vec3(print_volume.xy_data.x, print_volume.xy_data.y, print_volume.z_data.x);
		pv_check_max = world_pos.xyz - vec3(print_volume.xy_data.z, print_volume.xy_data.w, print_volume.z_data.y);
	}
	else if (print_volume.type == 1) {
		// circle
		float delta_radius = print_volume.xy_data.z - distance(world_pos.xy, print_volume.xy_data.xy);
		pv_check_min = vec3(delta_radius, 0.0, world_pos.z - print_volume.z_data.x);
		pv_check_max = vec3(0.0, 0.0, world_pos.z - print_volume.z_data.y);
	}
	color.rgb = (any(lessThan(pv_check_min, ZERO)) || any(greaterThan(pv_check_max, ZERO))) ? mix(color.rgb, ZERO, 0.3333) : color.rgb;

    vec3 normal = normalize(eye_normal);
    vec3 view_dir = normalize(-eye_position);

    vec3 top_dir = key_light_dir();
    float NdotL_top = max(dot(normal, top_dir), 0.0);
    float diffuse = INTENSITY_AMBIENT + NdotL_top * LIGHT_TOP_DIFFUSE;
    vec3 half_top = normalize(top_dir + view_dir);
    float specular = LIGHT_TOP_SPECULAR * pow(max(dot(normal, half_top), 0.0), LIGHT_TOP_SHININESS);

    float NdotL_front = max(dot(normal, LIGHT_FRONT_DIR), 0.0);
    diffuse += NdotL_front * LIGHT_FRONT_DIFFUSE;
    vec3 half_front = normalize(LIGHT_FRONT_DIR + view_dir);
    specular += LIGHT_FRONT_SPECULAR * pow(max(dot(normal, half_front), 0.0), LIGHT_FRONT_SHININESS);
    vec3 window_reflection = compute_window_reflection(normal, view_dir);
    // The environment map, when on, replaces the window reflection.
    vec3 reflection = window_reflection;
    float diffuse_share = 1.0;
    if (use_env_map) {
        vec4 env = env_reflection(normal, env_ortho ? vec3(0.0, 0.0, 1.0) : view_dir);
        reflection = env.rgb;
        diffuse_share = 1.0 - env.a;
    }

    // SSAO is applied in a post-process pass; the base lighting stays as it is here.
    float shade = shadow_shade();

    out_color = vec4(clamp((vec3(specular) + reflection + color.rgb * diffuse * diffuse_share) * PHONG_BRIGHTNESS * shade, vec3(0.0), vec3(1.0)), color.a);
}
