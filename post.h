// The shaders (GLSL) of the screen stage in post.c.inc: contact shading (soft shade where things touch, worked out from
// the depth picture), outlines and filters. The stage runs once a frame between the 3D scene's passes and the game's
// own effects (bloom, depth of field), so the HUD is never touched.
//
//   CONTACT_FS       works out the contact shading, at half size
//   PICTURE_FS       filter, outlines, contact shading and colours in one go; reads a copy of the picture
//   CONTACT_ONLY_FS  the short way when only the contact shading is on
//
// Distances are in game units (1 unit = about 1 cm). Colours are as the game has them before its own brightness curve,
// so the numbers look darker here than on screen. "uv" is a place in the picture from 0 to 1.
#pragma once

// One triangle that covers the whole screen.
#define SCREEN_VS \
    "#version 450\n" \
    "void main() {\n" \
    "  vec2 corner = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n" \
    "  gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);\n" \
    "}\n"

// The values all screen shaders get. The layout must match ScreenConstants in post.c.inc.
#define SCREEN_CONSTANTS \
    "layout(push_constant) uniform ScreenConstants {\n" \
    "  vec4 projection;\n" /* depth A, depth B, x scale, y scale */ \
    "  vec4 size;\n"       /* width, height (pixels), TextureDetail, FarDetail */ \
    "  vec4 contact;\n"    /* on or off, radius, strength, how far away it still shows */ \
    "  vec4 look;\n"       /* filter number, outline thickness, steps of light, saturation */ \
    "  vec4 colour;\n"     /* contrast, warmth, vignette, sharpen */ \
    "  vec4 cel;\n"        /* CelTarget, OutlineScales, not used .. */ \
    "} pc;\n" \
    "#define PICTURE_SIZE     pc.size.xy\n" \
    "#define TEXTURE_DETAIL   pc.size.z\n" \
    "#define FAR_DETAIL       pc.size.w\n" \
    "#define CONTACT_ON       (pc.contact.x > 0.5)\n" \
    "#define CONTACT_RADIUS   pc.contact.y\n" \
    "#define CONTACT_STRENGTH pc.contact.z\n" \
    "#define CONTACT_REACH    pc.contact.w\n" \
    "#define FILTER           int(pc.look.x + 0.5)\n" \
    "#define OUTLINE          pc.look.y\n" \
    "#define BANDS            pc.look.z\n" \
    "#define SATURATION       pc.look.w\n" \
    "#define CONTRAST         pc.colour.x\n" \
    "#define WARMTH           pc.colour.y\n" \
    "#define VIGNETTE         pc.colour.z\n" \
    "#define SHARPEN          pc.colour.w\n" \
    "#define NO_PLANT_LINES   (int(pc.cel.x + 0.5) == 1)\n" \
    "#define ONLY_CHARACTERS  (int(pc.cel.x + 0.5) == 2)\n" \
    "#define LINES_SCALE      (pc.cel.y > 0.5)\n" \
    "const float SKY = 0.99999;\n" /* a depth value from here on is the sky: nothing was drawn there */ \
    "const float FULL_TURN = 6.2832;\n" \
    "const float FULL_LINES = 800.0;\n" /* so far away lines keep their full width (OutlineScales) */ \
    "const float GOLDEN_ANGLE = 2.39996;\n" /* turning by this each time spreads points evenly over a disc */ \
    /* A value of the depth picture (0 to 1) as the distance from the camera. */ \
    "float distance_of(float depth) {\n" \
    "  return pc.projection.y / min(depth + pc.projection.x, -1e-9);\n" \
    "}\n"

// Contact shading is worked out for every second pixel in both directions, with the distance it belongs to beside it
// (CONTACT_FS). This brings it to full size and averages its noise away without crossing edges: 4 x 4 of those pixels
// around the place, in 8 reads of 4. Pixels at another distance than z hardly count.
#define CONTACT_SHADE \
    "float contact_shade(vec2 pixel_position, float z) {\n" \
    "  vec2 position = pixel_position * 0.5 - 0.25;\n" \
    "  vec2 whole = floor(position);\n" \
    "  vec2 part = position - whole;\n" \
    "  vec2 texel = 1.0 / vec2(textureSize(shade_picture, 0));\n" \
    "  vec4 column_weights = vec4(1.0 - part.x, 1.0, 1.0, part.x);\n" \
    "  vec4 row_weights = vec4(1.0 - part.y, 1.0, 1.0, part.y);\n" \
    "  float sum = 0.0;\n" \
    "  float total_weight = 0.0;\n" \
    "  for (int y = 0; y < 2; y++) {\n" \
    "    for (int x = 0; x < 2; x++) {\n" \
    "      vec2 uv = (whole + vec2(x, y) * 2.0) * texel;\n" \
    "      vec4 shades = textureGather(shade_picture, uv, 0);\n" \
    "      vec4 distance_error = abs(textureGather(shade_picture, uv, 1) - z) / (z * 0.012 + 2.0);\n" \
    /* The small second part: where nothing lies at this distance (a thin blade), the nearest in distance counts. */ \
    "      vec4 weights = max(1.0 - distance_error, 0.0) + 1e-3 / (1.0 + distance_error * distance_error);\n" \
    "      vec2 columns = vec2(column_weights[x * 2], column_weights[x * 2 + 1]);\n" \
    "      vec2 rows = vec2(row_weights[y * 2], row_weights[y * 2 + 1]);\n" \
    /* (the order in which textureGather returns its four pixels) */ \
    "      weights *= vec4(columns.x * rows.y, columns.y * rows.y, columns.y * rows.x, columns.x * rows.x);\n" \
    "      sum += dot(shades, weights);\n" \
    "      total_weight += dot(weights, vec4(1.0));\n" \
    "    }\n" \
    "  }\n" \
    "  return sum / total_weight;\n" \
    "}\n"

// ---------------------------------------- contact shading
// For each pixel: look at 14 points around it. The more of them stand out above its surface, the darker it gets.
static const char *CONTACT_FS =
    "#version 450\n"
    SCREEN_CONSTANTS
    "layout(set = 0, binding = 0) uniform sampler2D depth_picture;\n"
    "layout(location = 0) out vec4 result;\n"  // x: light that is left (1 = no shade), y: distance
    "\n"
    // The point of the scene that is seen at uv, relative to the camera (z = distance).
    "vec3 point_at(vec2 uv) {\n"
    "  float z = distance_of(textureLod(depth_picture, uv, 0.0).x);\n"
    "  return vec3((uv * 2.0 - 1.0) * z / pc.projection.zw, z);\n"
    "}\n"
    "\n"
    // The direction the surface faces, from the neighbour pixels. Of left and right (above and below) the one that
    // is nearer in depth counts: the other may lie beyond an edge.
    "vec3 surface_normal(vec2 uv, vec3 point, vec2 pixel) {\n"
    "  vec3 left = point - point_at(uv - vec2(pixel.x, 0));\n"
    "  vec3 right = point_at(uv + vec2(pixel.x, 0)) - point;\n"
    "  vec3 above = point - point_at(uv - vec2(0, pixel.y));\n"
    "  vec3 below = point_at(uv + vec2(0, pixel.y)) - point;\n"
    "  vec3 along_x = abs(left.z) < abs(right.z) ? left : right;\n"
    "  vec3 along_y = abs(above.z) < abs(below.z) ? above : below;\n"
    "  vec3 normal = normalize(cross(along_x, along_y));\n"
    "  if (dot(normal, point) > 0.0) normal = -normal;\n"  // (always towards the camera)
    "  return normal;\n"
    "}\n"
    "\n"
    "void main() {\n"
    "  vec2 pixel = 1.0 / PICTURE_SIZE;\n"
    "  vec2 uv = (floor(gl_FragCoord.xy) * 2.0 + 0.5) * pixel;\n"  // (this picture has half the size)
    "  float depth = textureLod(depth_picture, uv, 0.0).x;\n"
    "  vec3 point = point_at(uv);\n"
    "  result = vec4(1.0, min(point.z, 60000.0), 0.0, 0.0);\n"  // (60000: near the most a 16-bit float can hold)
    "  if (depth >= SKY) return;\n"
    "  vec3 normal = surface_normal(uv, point, pixel);\n"
    "\n"
    "  float radius_pixels = CONTACT_RADIUS * pc.projection.w * 0.5 * pc.size.y / point.z;\n"
    "  float fade = 1.0 - smoothstep(CONTACT_REACH * 0.5, CONTACT_REACH, point.z);\n"
    "  if (radius_pixels < 1.5 || fade <= 0.0) return;\n"
    "  radius_pixels = min(radius_pixels, pc.size.y * 0.22);\n"
    "\n"
    // Every pixel turns its 14 points by another angle; contact_shade averages the noise this makes.
    "  float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));\n"
    "  float start_angle = FULL_TURN * noise;\n"
    "  float jitter = fract(start_angle * 7.13);\n"
    "  float sum = 0.0;\n"
    "  float count = 0.0;\n"
    "  const int POINTS = 14;\n"
    "  for (int i = 0; i < POINTS; i++) {\n"
    "    float reach = (float(i) + 0.35 + 0.6 * jitter) / float(POINTS);\n"
    "    float angle = start_angle + float(i) * GOLDEN_ANGLE;\n"
    "    reach = reach * reach;\n"  // (more points close by)
    "    vec2 direction = vec2(cos(angle), sin(angle));\n"
    "    vec2 other_uv = uv + direction * max(radius_pixels * reach, 1.0 + float(i) * 0.3) * pixel;\n"
    "    if (any(lessThan(other_uv, vec2(0))) || any(greaterThan(other_uv, vec2(1)))) continue;\n"
    "    vec3 to_other = point_at(other_uv) - point;\n"
    "    float length_squared = dot(to_other, to_other);\n"
    "    float height = dot(to_other, normal) / sqrt(length_squared + 1e-4);\n"  // above the surface, -1 to 1
    "    float nearness = clamp(1.0 - length_squared / (CONTACT_RADIUS * CONTACT_RADIUS), 0.0, 1.0);\n"
    // 0.12, and more far away: flat ground must not shade itself through rounding errors.
    "    sum += max(height - 0.12 - point.z * 1.5e-5, 0.0) * nearness;\n"
    "    count += 1.0;\n"
    "  }\n"
    "  float light_left = 1.0 - sum / max(count, 1.0) * 2.4;\n"
    "  light_left = clamp(light_left, 0.0, 1.0);\n"
    "  result.x = mix(1.0, light_left, fade);\n"
    "}\n";

// ---------------------------------------- filters, outlines, colours
static const char *PICTURE_FS =
    "#version 450\n"
    SCREEN_CONSTANTS
    "layout(set = 0, binding = 0) uniform sampler2D depth_picture;\n"
    "layout(set = 0, binding = 1) uniform sampler2D colour_picture;\n"
    "layout(set = 0, binding = 2) uniform sampler2D shade_picture;\n"
    "layout(location = 0) out vec4 result;\n"
    "vec2 pixel;\n"  // the size of one pixel in uv
    "\n"
    "float brightness(vec3 colour) {\n"
    "  return dot(colour, vec3(.299, .587, .114));\n"
    "}\n"
    "vec3 colour_at(vec2 uv) {\n"
    "  return textureLod(colour_picture, uv, 0.0).rgb;\n"
    "}\n"
    "float distance_at(vec2 uv) {\n"
    "  return distance_of(textureLod(depth_picture, uv, 0.0).x);\n"
    "}\n"
    "\n"
    // The picture's fourth channel holds marks (16 bits, 0 to 65535). The module's own grass writes GRASS_MARK there.
    // 0 is written by the game's plants or by characters, whichever CelTarget needs (see Twins in visuals.c).
    "float mark_at(vec2 uv) {\n"
    "  return texelFetch(colour_picture, ivec2(clamp(uv, vec2(0), vec2(0.99999)) * PICTURE_SIZE), 0).a * 65535.0;\n"
    "}\n"
    "bool is_grass(vec2 uv) {\n"
    "  return abs(mark_at(uv) - 1234.0) < 0.6;\n"
    "}\n"
    "bool is_marked(vec2 uv) {\n"
    "  return mark_at(uv) < 0.5;\n"
    "}\n"
    // Does what is seen at uv get the cel shading, and may it have an outline?
    "bool gets_cel(vec2 uv) {\n"
    "  return !ONLY_CHARACTERS || is_marked(uv);\n"
    "}\n"
    "bool gets_lines(vec2 uv) {\n"
    "  if (is_grass(uv)) return false;\n"
    "  if (ONLY_CHARACTERS) return is_marked(uv);\n"
    "  return !(NO_PLANT_LINES && is_marked(uv));\n"
    "}\n"
    "\n"
    CONTACT_SHADE
    "\n"
    // Smooth areas of colour with hard borders (a Kuwahara filter): takes the photo look out of textures.
    // Of the four squares that touch in this pixel, the one with the most even colour gives its average.
    "vec3 paint(vec2 uv, int radius) {\n"
    "  vec3 best = vec3(0);\n"
    "  float best_variance = 1e9;\n"
    "  for (int square = 0; square < 4; square++) {\n"
    "    vec2 direction = vec2((square & 1) == 0 ? -1 : 1, (square & 2) == 0 ? -1 : 1);\n"
    "    vec3 mean = vec3(0);\n"
    "    vec3 mean_of_squares = vec3(0);\n"
    "    float total_weight = 0.0;\n"
    "    for (int y = 0; y <= radius; y += 2) {\n"
    "      for (int x = 0; x <= radius; x += 2) {\n"
    // One read between four pixels is their average. At the square's border there is no next pixel to share with.
    "        vec2 has_next = vec2(x < radius, y < radius);\n"
    "        float weight = (1.0 + has_next.x) * (1.0 + has_next.y);\n"
    "        vec3 colour = colour_at(uv + direction * (vec2(x, y) + 0.5 * has_next) * pixel);\n"
    "        mean += colour * weight;\n"
    "        mean_of_squares += colour * colour * weight;\n"
    "        total_weight += weight;\n"
    "      }\n"
    "    }\n"
    "    mean /= total_weight;\n"
    "    vec3 variances = abs(mean_of_squares / total_weight - mean * mean);\n"
    "    float variance = variances.r + variances.g + variances.b;\n"
    "    if (variance < best_variance) {\n"
    "      best_variance = variance;\n"
    "      best = mean;\n"
    "    }\n"
    "  }\n"
    "  return best;\n"
    "}\n"
    "\n"
    // Outlines of painting and ink: how strong a line is here (0 to 1), where the depth bends or breaks.
    "float drawn_edge(vec2 uv, float depth, float thickness) {\n"
    "  float z = distance_of(depth);\n"
    "  vec2 radius = pixel * thickness;\n"
    "  float strength = 0.0;\n"
    "  for (int i = 0; i < 4; i++) {\n"
    "    float angle = float(i) * 0.7854;\n"  // 45 degrees
    "    vec2 offset = vec2(cos(angle), sin(angle)) * radius;\n"
    "    float one_side = distance_at(uv + offset);\n"
    "    float other_side = distance_at(uv - offset);\n"
    // (only the near side gets the line)
    "    strength = max(strength, max(one_side + other_side - 2.0 * z, 0.0) / z);\n"
    "  }\n"
    "  strength = smoothstep(0.012, 0.05, strength);\n"
    "  if (strength <= 0.0) return 0.0;\n"
    "\n"
    // Hardly a line around what is thinner than a few pixels (blades of grass, twigs): there both sides lie behind.
    "  float thin = 0.0;\n"
    "  radius = pixel * 7.0 * pc.size.y / 1080.0;\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    float angle = float(i) * 0.3927;\n"  // 22.5 degrees
    "    vec2 offset = vec2(cos(angle), sin(angle)) * radius;\n"
    "    float one_side = distance_at(uv + offset);\n"
    "    float other_side = distance_at(uv - offset);\n"
    "    thin = max(thin, smoothstep(0.004, 0.012, (min(one_side, other_side) - z) / z));\n"
    "  }\n"
    "  return strength * (1.0 - 0.85 * thin);\n"
    "}\n"
    "\n"
    // ---- Cel shading. The light is taken from a wide average that stays on the surface, so that its steps make clean
    // shapes and do not follow the texture. The texture itself is flattened, not smeared. No lines on the grass.
    "\n"
    // The light on the surface around uv: the average brightness (its square root) within the radius (pixels).
    "float wide_light(vec2 uv, float z, float radius) {\n"
    "  float sum = 0.0;\n"
    "  float total_weight = 0.0;\n"
    // How much the distance changes per pixel, so that points on a slanted surface still count as the same surface.
    "  vec2 step_x = vec2(3.0 * pixel.x, 0);\n"
    "  vec2 step_y = vec2(0, 3.0 * pixel.y);\n"
    "  float slope_x = (distance_at(uv + step_x) - distance_at(uv - step_x)) / 6.0;\n"
    "  float slope_y = (distance_at(uv + step_y) - distance_at(uv - step_y)) / 6.0;\n"
    "  if (abs(slope_x) + abs(slope_y) > z * 0.006) slope_x = slope_y = 0.0;\n"  // (an edge: no slope to follow)
    "  for (int i = 0; i < 20; i++) {\n"
    "    float point_radius = sqrt((float(i) + 0.5) / 20.0) * radius;\n"
    "    float angle = float(i) * GOLDEN_ANGLE;\n"
    "    vec2 offset = vec2(cos(angle), sin(angle)) * point_radius;\n"
    "    vec2 point_uv = uv + offset * pixel;\n"
    "    float off_surface = abs(distance_at(point_uv) - z - slope_x * offset.x - slope_y * offset.y);\n"
    "    float error = off_surface / (z * 0.03 + 4.0);\n"
    "    float weight = max(1.0 - error, 0.0) * (1.0 - 0.8 * point_radius / radius);\n"
    "    sum += sqrt(brightness(colour_at(point_uv))) * weight;\n"
    "    total_weight += weight;\n"
    "  }\n"
    "  return total_weight > 0.0 ? sum / total_weight : sqrt(brightness(colour_at(uv)));\n"
    "}\n"
    "\n"
    // x in "count" steps per 1, with a short soft passage between two steps.
    "float in_steps(float x, float count) {\n"
    "  float scaled = x * count;\n"
    "  float part = fract(scaled);\n"
    "  return (floor(scaled) + smoothstep(0.3, 0.7, part)) / count;\n"
    "}\n"
    "\n"
    // Outlines of the cel shading: how strong a line is here (0 to 1). The line lies on what is BEHIND, just outside
    // the edge, so that it covers nothing of a hunter or a weapon.
    // How far this point lies behind what is around it on a circle (as a part of its distance), and the nearest point of
    // the circle, that is what stands in front.
    "float step_back(vec2 uv, float z, vec2 radius, out float front_z, out vec2 front_uv) {\n"
    "  float strength = 0.0;\n"
    "  front_z = z;\n"
    "  front_uv = uv;\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    float angle = float(i) * 0.3927;\n"  // 22.5 degrees
    "    vec2 offset = vec2(cos(angle), sin(angle)) * radius;\n"
    "    float one_side = distance_at(uv + offset);\n"
    "    float other_side = distance_at(uv - offset);\n"
    "    strength = max(strength, (2.0 * z - one_side - other_side) / z);\n"
    "    if (min(one_side, other_side) < front_z) {\n"
    "      front_z = min(one_side, other_side);\n"
    "      front_uv = one_side < other_side ? uv + offset : uv - offset;\n"
    "    }\n"
    "  }\n"
    "  return strength;\n"
    "}\n"
    "float lines(vec2 uv, float z, float thickness) {\n"
    "  float front_z;\n"
    "  vec2 front_uv;\n"
    "  float strength = step_back(uv, z, pixel * thickness, front_z, front_uv);\n"
    // OutlineScales: up to 8 m away the line has its full width, from there on it gets thinner like what it goes
    // around. A line thinner than a pixel is a fainter one instead: it would flicker.
    "  float faint = 1.0;\n"
    "  if (LINES_SCALE && front_z > FULL_LINES && strength > 0.0) {\n"
    "    float width = thickness * FULL_LINES / front_z;\n"
    "    strength = step_back(uv, z, pixel * max(width, 1.0), front_z, front_uv);\n"
    "    faint = clamp(width, 0.5, 1.0);\n"
    "  }\n"
    // Around a character (this point is not on one itself): far away it stands as far before the grass as near the
    // camera, but that is less as a part of the distance.
    "  bool around_character = ONLY_CHARACTERS && !is_marked(uv);\n"
    "  float easier = around_character ? min(1.0, FULL_LINES / front_z) : 1.0;\n"
    "  strength /= easier;\n"
    "  strength = max(smoothstep(0.03, 0.07, strength), 0.4 * smoothstep(0.012, 0.03, strength))\n"
    "      * (1.0 - smoothstep(5000.0, 14000.0, front_z)) * faint;\n"
    "  if (strength <= 0.0 || !gets_lines(front_uv)) return 0.0;\n"
    // (no leaves there, and what is thin is an arm or a weapon)
    "  if (around_character) return strength;\n"
    "\n"
    // Leaves, stalks and weeds get no line. How they are found: on two rings around the point in front, near and far
    // change more often than the two times of a clean outline.
    "  float changes_seen = 0.0;\n"
    "  vec2 radius = pixel * 8.0 * pc.size.y / 1080.0;\n"
    "  for (int ring = 0; ring < 2; ring++) {\n"
    "    float last_is_far = 0.0;\n"
    "    float changes = 0.0;\n"
    "    float far_count = 0.0;\n"
    "    for (int i = 0; i <= 16; i++) {\n"
    "      float angle = float(i) * 0.3927;\n"
    "      float is_far = step(front_z * 1.012, distance_at(front_uv + vec2(cos(angle), sin(angle)) * radius));\n"
    "      if (i > 0) {\n"
    "        changes += abs(is_far - last_is_far);\n"
    "        far_count += is_far;\n"
    "      }\n"
    "      last_is_far = is_far;\n"
    "    }\n"
    "    changes_seen = max(changes_seen, changes - float(ring));\n"
    // On the small ring some points must be far (else there is no real edge) but not all (else it is a thin tip).
    "    if (ring == 0) strength *= smoothstep(1.5, 3.5, far_count) * (1.0 - smoothstep(13.0, 15.0, far_count));\n"
    "    radius *= 2.2;\n"
    "  }\n"
    "  return strength * (1.0 - 0.95 * smoothstep(2.5, 4.0, changes_seen));\n"
    "}\n"
    "\n"
    // The cel shading's colour of a pixel. scale = picture height / 1080, shade = contact shading (1 = none).
    "vec3 cel(vec2 uv, float z, bool sky, float shade, float scale) {\n"
    "  bool grass = is_grass(uv);\n"
    // How much of the texture stays: near the camera as TextureDetail says, far away also as FarDetail says. The module's
    // own grass is always painted over far away: it is calmer that way.
    "  float near = 1.0 - smoothstep(2500.0, 7000.0, z);\n"
    "  float keep = TEXTURE_DETAIL * mix(grass ? 0.0 : FAR_DETAIL, 1.0, near);\n"
    "  vec3 colour = sky || keep < 1.0 ? paint(uv, int(clamp(2.0 * scale + 0.5, 2.0, 5.0))) : colour_at(uv);\n"
    "  if (!sky && keep < 1.0) colour = mix(colour, colour_at(uv), keep);\n"
    "  float bands = max(BANDS, 2.0);\n"
    "  if (sky) {\n"
    "    float sky_light = sqrt(brightness(colour));\n"
    "    vec3 stepped_sky = colour * pow(in_steps(sky_light, bands * 2.0) / max(sky_light, 1e-3), 1.0);\n"
    "    return mix(vec3(brightness(colour)), stepped_sky, 1.15);\n"
    "  }\n"
    "\n"
    // Split the pixel's brightness into the light on the surface and what the texture adds to it.
    "  float light = max(wide_light(uv, z, mix(26.0, 44.0, keep) * scale), 0.02);\n"
    "  float own = max(sqrt(brightness(colour)), 0.02);\n"
    "  float texture_part = own / light;\n"
    "  texture_part = 1.0 + (texture_part - 1.0) * mix(grass ? 0.35 : 0.6, grass ? 0.8 : 1.0, keep);\n"
    "\n"
    // The light in steps, never far from the real light. Near the camera (up to 12 m) there are no steps: they left
    // cloudy patches on faces and armour. They fade in from 12 to 30 m and get softer again further away.
    "  float smooth_light = light * mix(1.0, shade, 0.6);\n"
    "  float stepped_light = clamp(max(in_steps(smooth_light * 1.3, bands) / 1.18, 0.62 / bands),\n"
    "                              smooth_light * mix(0.74, 0.88, keep),\n"
    "                              smooth_light * mix(1.22, 1.1, keep));\n"
    "  float steps_near = mix(1.0, smoothstep(1200.0, 3000.0, z), TEXTURE_DETAIL);\n"
    "  float steps_far = 0.8 - 0.55 * smoothstep(1500.0, 5000.0, z);\n"
    "  float wanted = mix(smooth_light, stepped_light, min(steps_near, steps_far)) * texture_part;\n"
    "  colour *= (wanted * wanted) / (own * own);\n"
    "  return max(mix(vec3(brightness(colour)), colour, 1.18), 0.0);\n"
    "}\n"
    "\n"
    // Ink drawing: black, hatching or paper, by how bright the (painted) colour is.
    "vec3 ink(vec3 colour, vec2 uv, bool sky, float shade, float scale) {\n"
    "  const vec3 INK = vec3(0.03, 0.028, 0.035);\n"
    "  const vec3 PAPER = vec3(0.40, 0.385, 0.35);\n"
    "  float light = brightness(colour) * shade;\n"
    "  if (sky) light = max(light, 0.3);\n"
    "  float hatching = step(0.5, fract((gl_FragCoord.x + gl_FragCoord.y) / (5.0 * scale)));\n"
    "  float paper = light < 0.045 ? 0.0 : light < 0.13 ? hatching : 1.0;\n"
    "  vec3 drawing = mix(INK, PAPER * (0.75 + 0.4 * smoothstep(0.1, 0.6, light)), paper);\n"
    "  return mix(drawing, drawing * colour_at(uv) / max(light, 0.05), 0.18);\n"  // (a hint of the real colour)
    "}\n"
    "\n"
    // The filters that only change colours: 4 to 7.
    "vec3 colour_filter(int number, vec3 colour) {\n"
    "  float light = brightness(colour);\n"
    "  if (number == 4) {\n"  // vivid
    "    colour = mix(vec3(light), colour, 1.35);\n"
    "    colour = colour * colour * (3.0 - 2.0 * colour) * 0.55 + colour * 0.45;\n"
    "  }\n"
    "  if (number == 5) {\n"  // film: cool shadows, warm lights
    "    colour = mix(vec3(light), colour, 0.72);\n"
    "    vec3 cool = colour * vec3(0.92, 0.97, 1.08);\n"
    "    vec3 warm = colour * vec3(1.10, 1.02, 0.88);\n"
    "    colour = mix(cool, warm, smoothstep(0.15, 0.75, light));\n"
    "    colour = colour * 0.94 + 0.025;\n"
    "  }\n"
    "  if (number == 6) colour = mix(colour, vec3(light) * vec3(1.12, 0.96, 0.74), 0.85);\n"         // old photograph
    "  if (number == 7) colour = mix(vec3(light), colour, 0.55) * vec3(0.60, 0.74, 1.12) * 0.62;\n"  // night
    "  return colour;\n"
    "}\n"
    "\n"
    // The colour settings that work with any filter.
    "vec3 colour_settings(vec3 colour, vec2 uv) {\n"
    "  colour = mix(vec3(brightness(colour)), colour, SATURATION);\n"
    "  colour = (colour - 0.35) * CONTRAST + 0.35;\n"
    "  colour *= vec3(1.0 + 0.12 * WARMTH, 1.0, 1.0 - 0.14 * WARMTH);\n"
    "  vec2 from_middle = uv - 0.5;\n"
    "  colour *= 1.0 - VIGNETTE * smoothstep(0.25, 0.75, length(from_middle) * 1.1);\n"
    "  return colour;\n"
    "}\n"
    "\n"
    "void main() {\n"
    "  pixel = 1.0 / PICTURE_SIZE;\n"
    "  vec2 uv = gl_FragCoord.xy * pixel;\n"
    "  vec4 source = textureLod(colour_picture, uv, 0.0);\n"
    "  vec3 colour = source.rgb;\n"
    "  float depth = textureLod(depth_picture, uv, 0.0).x;\n"
    "  float z = distance_of(depth);\n"
    "  bool sky = depth >= SKY;\n"
    "  int number = FILTER;\n"  // 0 off, 1 cel shading, 2 painting, 3 ink, 4 to 7 colour_filter
    "  float scale = pc.size.y / 1080.0;\n"
    "\n"
    "  if (SHARPEN > 0.0 && number == 0) {\n"
    "    vec3 around = (colour_at(uv + vec2(pixel.x, 0)) + colour_at(uv - vec2(pixel.x, 0))\n"
    "                 + colour_at(uv + vec2(0, pixel.y)) + colour_at(uv - vec2(0, pixel.y))) * 0.25;\n"
    "    colour += (colour - around) * SHARPEN;\n"
    "  }\n"
    "  if (number == 2 || number == 3) {\n"
    "    colour = paint(uv, int(clamp((number == 2 ? 5.0 : 3.0) * scale + 0.5, 2.0, 9.0)));\n"
    "  }\n"
    "\n"
    "  float shade = 1.0;\n"
    "  if (CONTACT_ON && !sky) {\n"
    "    shade = contact_shade(gl_FragCoord.xy, z);\n"
    "    shade = clamp(mix(1.0, shade, CONTACT_STRENGTH), 0.0, 1.0);\n"
    "  }\n"
    "\n"
    "  if (number == 1) {\n"
    "    colour = gets_cel(uv) ? cel(uv, z, sky, shade, scale) : colour * shade;\n"
    "    if (OUTLINE > 0.0) {\n"
    "      float line = lines(uv, z, max(1.0, 1.6 * scale * OUTLINE));\n"
    "      colour = mix(colour, colour * vec3(0.08, 0.07, 0.11), line);\n"
    "    }\n"
    "  } else if (number == 3) {\n"
    "    colour = ink(colour, uv, sky, shade, scale);\n"
    "  } else {\n"
    "    colour *= shade;\n"
    "  }\n"
    "  if (OUTLINE > 0.0 && number >= 2 && number <= 3 && !sky) {\n"
    "    float line = drawn_edge(uv, depth, max(1.0, 1.1 * scale * OUTLINE));\n"
    "    colour = mix(colour, colour * vec3(0.10, 0.09, 0.13), line * (1.0 - smoothstep(6000.0, 16000.0, z)));\n"
    "  }\n"
    "  colour = colour_filter(number, colour);\n"
    "  colour = colour_settings(colour, uv);\n"
    // The marks have done their work: put back 1, what the game expects there.
    "  result = vec4(max(colour, 0.0), is_grass(uv) || is_marked(uv) ? 1.0 : source.a);\n"
    "}\n";

// ---------------------------------------- contact shading alone
// The graphics card multiplies the result onto the picture (blending), so no copy of the picture is needed.
static const char *CONTACT_ONLY_FS =
    "#version 450\n"
    SCREEN_CONSTANTS
    "layout(set = 0, binding = 0) uniform sampler2D depth_picture;\n"
    "layout(set = 0, binding = 2) uniform sampler2D shade_picture;\n"
    "layout(location = 0) out vec4 result;\n"
    CONTACT_SHADE
    "void main() {\n"
    "  float depth = texelFetch(depth_picture, ivec2(gl_FragCoord.xy), 0).x;\n"
    "  float z = distance_of(depth);\n"
    "  if (depth >= SKY || z >= CONTACT_REACH) discard;\n"
    "  float shade = contact_shade(gl_FragCoord.xy, z);\n"
    "  result = vec4(clamp(mix(1.0, shade, CONTACT_STRENGTH), 0.0, 1.0));\n"
    "}\n";
