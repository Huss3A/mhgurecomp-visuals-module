// How high each place of a ground texture stands (part of visuals.c)
//
// The game's textures are photographs: nothing in them says what is a stone and what is earth. stone_heights() finds it
// out from the picture alone, the way one would by eye:
//   1. the picture is smoothed inside its shapes, but not across their edges
//   2. edges and dark lines are the walls between pieces; each piece is grown out to its walls
//   3. a piece that is greyer, brighter or smoother than the ground around it is a stone (or a stick, a plank ..)
//   4. stones stand up as a whole with rounded rims; earth and cracks are level
// It takes a tenth of a second per texture, so it runs on a background thread, and heights.c.inc keeps the result.
//
// All pictures here are squares of floats, WORK_SIZE wide: the texture with a border of its own repeat.

#define HEIGHT_SIZE 512  // of the finished picture of heights
#define BORDER 64
#define WORK_SIZE (HEIGHT_SIZE + 2 * BORDER)
#define WORK_PIXELS (WORK_SIZE * WORK_SIZE)

static float limit(float value, float low, float high) {
    return value < low ? low : value > high ? high : value;
}

// ---- smoothing. All of it goes round at the edges.
// The mean of "width" (odd) pixels in a row, for every row, or for every column. in and out must differ.
static void mean_rows(const float *in, float *out, int width) {
    int half = width / 2;
    for (int y = 0; y < WORK_SIZE; y++, in += WORK_SIZE, out += WORK_SIZE) {
        double sum = 0;
        for (int x = -half; x <= half; x++) sum += in[(x + WORK_SIZE) % WORK_SIZE];
        for (int x = 0; x < WORK_SIZE; x++) {
            out[x] = (float)(sum / width);
            sum += in[(x + half + 1) % WORK_SIZE] - in[(x - half + WORK_SIZE) % WORK_SIZE];
        }
    }
}
static void mean_columns(const float *in, float *out, int width) {
    int half = width / 2;
    double sum[WORK_SIZE] = {0};
    for (int y = -half; y <= half; y++) {
        const float *row = in + (y + WORK_SIZE) % WORK_SIZE * WORK_SIZE;
        for (int x = 0; x < WORK_SIZE; x++) sum[x] += row[x];
    }
    for (int y = 0; y < WORK_SIZE; y++) {
        const float *next = in + (y + half + 1) % WORK_SIZE * WORK_SIZE;
        const float *last = in + (y - half + WORK_SIZE) % WORK_SIZE * WORK_SIZE;
        for (int x = 0; x < WORK_SIZE; x++) {
            out[y * WORK_SIZE + x] = (float)(sum[x] / width);
            sum[x] += next[x] - last[x];
        }
    }
}
// spare: room for one picture. in and out may be the same.
static void mean_square(const float *in, float *out, int width, float *spare) {
    mean_rows(in, spare, width);
    mean_columns(spare, out, width);
}

// A Gauss curve: by itself if it is narrow, else as three means one after the other, which comes very close.
static void smooth(const float *in, float *out, float sigma, float *spare) {
    if (sigma >= 2) {
        int width = (int)sqrtf(4 * sigma * sigma + 1);  // the three means: of this odd width, some of them 2 wider
        if (width % 2 == 0) width--;
        int narrow = (int)roundf((12 * sigma * sigma - 3 * width * width - 12 * width - 9) / (-4.f * width - 4));
        for (int i = 0; i < 3; i++) mean_square(i ? out : in, out, i < narrow ? width : width + 2, spare);
        return;
    }
    float weight[9];
    int reach = (int)(4 * sigma + .5f);
    float sum = 0;
    for (int i = -reach; i <= reach; i++) sum += weight[abs(i)] = expf(-.5f * i * i / (sigma * sigma));
    for (int y = 0; y < WORK_SIZE; y++) {
        for (int x = 0; x < WORK_SIZE; x++) {
            float value = 0;
            for (int i = -reach; i <= reach; i++) {
                value += in[y * WORK_SIZE + (x + i + WORK_SIZE) % WORK_SIZE] * weight[abs(i)];
            }
            spare[y * WORK_SIZE + x] = value / sum;
        }
    }
    memset(out, 0, WORK_PIXELS * sizeof *out);
    for (int y = 0; y < WORK_SIZE; y++) {
        for (int i = -reach; i <= reach; i++) {
            const float *row = spare + (y + i + WORK_SIZE) % WORK_SIZE * WORK_SIZE;
            for (int x = 0; x < WORK_SIZE; x++) out[y * WORK_SIZE + x] += row[x] * weight[abs(i)] / sum;
        }
    }
}

// Smooths what varies less than "edge" (its square) and leaves edges as they are (a guided filter). room: 4 pictures.
static void smooth_inside(float *picture, int width, float edge, float *room) {
    float *mean = room, *part = room + WORK_PIXELS, *rest = room + 2 * WORK_PIXELS, *spare = room + 3 * WORK_PIXELS;
    mean_square(picture, mean, width, spare);
    for (int i = 0; i < WORK_PIXELS; i++) rest[i] = picture[i] * picture[i];
    mean_square(rest, rest, width, spare);
    for (int i = 0; i < WORK_PIXELS; i++) {
        float varies = fmaxf(rest[i] - mean[i] * mean[i], 0);
        part[i] = varies / (varies + edge);
        rest[i] = mean[i] * (1 - part[i]);
    }
    mean_square(part, part, width, spare);
    mean_square(rest, rest, width, spare);
    for (int i = 0; i < WORK_PIXELS; i++) picture[i] = part[i] * picture[i] + rest[i];
}

// ---- pieces
// The value below which "part" (0 to 1) of all values lie. They must not be negative.
static float value_at(const float *values, int count, float part) {
    enum { STEPS = 8192 };
    uint32_t histogram[STEPS] = {0};
    float top = 1e-9f;
    for (int i = 0; i < count; i++) top = fmaxf(top, values[i]);
    for (int i = 0; i < count; i++) histogram[(int)(values[i] / top * (STEPS - 1))]++;
    uint32_t below = 0;
    int step = 0;
    while (step < STEPS - 1 && below + histogram[step] < part * count) below += histogram[step++];
    return fmaxf((step + .5f) / STEPS * top, 1e-9f);
}

static int first_of(int *same, int i) {
    while (same[i] != i) i = same[i] = same[same[i]];
    return i;
}
// Numbers the connected pieces of "inside" from 1 (0: outside), returns how many. corners: do pixels that only touch at
// a corner belong together?
static int number_pieces(const uint8_t *inside, int *piece, bool corners) {
    int *same = malloc(WORK_PIXELS * sizeof *same), count = 0;
    for (int i = 0; i < WORK_PIXELS; i++) {
        same[i] = i;
        if (!inside[i]) continue;
        int x = i % WORK_SIZE, y = i / WORK_SIZE;
        int beside[4] = {x ? i - 1 : -1, y ? i - WORK_SIZE : -1, -1, -1};
        if (corners && y && x) beside[2] = i - WORK_SIZE - 1;
        if (corners && y && x < WORK_SIZE - 1) beside[3] = i - WORK_SIZE + 1;
        for (int k = 0; k < 4; k++) {
            if (beside[k] < 0 || !inside[beside[k]]) continue;
            int a = first_of(same, i), b = first_of(same, beside[k]);
            if (a < b) same[b] = a;
            else same[a] = b;
        }
    }
    for (int i = 0; i < WORK_PIXELS; i++) {  // (the first of a piece comes before all others of it)
        int first = inside[i] ? first_of(same, i) : -1;
        piece[i] = first < 0 ? 0 : first == i ? ++count : piece[first];
    }
    free(same);
    return count;
}

// Takes pieces of fewer than "least" pixels out of "inside".
static void drop_specks(uint8_t *inside, int least, int *piece) {
    int count = number_pieces(inside, piece, true);
    int *size = calloc((size_t)count + 1, sizeof *size);
    for (int i = 0; i < WORK_PIXELS; i++) size[piece[i]]++;
    for (int i = 0; i < WORK_PIXELS; i++) inside[i] = inside[i] && size[piece[i]] >= least;
    free(size);
}

// For each pixel the nearest one that is set in "marked" (-1: none at all), found by passing it on from pixel to pixel.
static void find_nearest(const uint8_t *marked, int *nearest) {
    for (int i = 0; i < WORK_PIXELS; i++) nearest[i] = marked[i] ? i : -1;
    for (int turn = 0; turn < 2; turn++) {
        int step = turn ? -1 : 1;
        for (int row = 0; row < WORK_SIZE; row++) {
            int y = turn ? WORK_SIZE - 1 - row : row;
            for (int way = 0; way < 2; way++) {  // along the row, and back
                int dx = way ? -step : step;
                for (int column = 0; column < WORK_SIZE; column++) {
                    int x = dx > 0 ? column : WORK_SIZE - 1 - column, i = y * WORK_SIZE + x;
                    int from[4][2] = {{x - dx, y}, {x, y - step}, {x - 1, y - step}, {x + 1, y - step}};
                    for (int k = 0; k < (way ? 1 : 4); k++) {
                        int fx = from[k][0], fy = from[k][1];
                        if (fx < 0 || fy < 0 || fx >= WORK_SIZE || fy >= WORK_SIZE) continue;
                        int other = nearest[fy * WORK_SIZE + fx], own = nearest[i];
                        if (other < 0 || other == own) continue;
                        int ox = other % WORK_SIZE - x, oy = other / WORK_SIZE - y;
                        int mx = own % WORK_SIZE - x, my = own / WORK_SIZE - y;
                        if (own < 0 || ox * ox + oy * oy < mx * mx + my * my) nearest[i] = other;
                    }
                }
            }
        }
    }
}

// The mean of "values" over each piece (number 0: everything that is in none).
static void mean_of_pieces(const float *values, const int *piece, int count, double *mean) {
    int *size = calloc((size_t)count + 1, sizeof *size);
    memset(mean, 0, ((size_t)count + 1) * sizeof *mean);
    for (int i = 0; i < WORK_PIXELS; i++) {
        mean[piece[i]] += values[i];
        size[piece[i]]++;
    }
    for (int k = 0; k <= count; k++) mean[k] /= size[k] ? size[k] : 1;
    free(size);
}

// ---- the heights
// pixels: the texture at HEIGHT_SIZE, 4 bytes each. heights: 0 = earth, 255 = highest. false: no memory.
static bool stone_heights(const uint8_t *pixels, uint8_t *heights) {
    enum { LIGHT, SMOOTH, DARK, GRAIN, RED, GREEN, GREY, LEAFY, PLACE, WIDE, RESULT, EDGE, ROOM, PICTURES = ROOM + 4 };
    float *all = malloc((size_t)PICTURES * WORK_PIXELS * sizeof *all);
    int *piece = malloc(WORK_PIXELS * sizeof *piece), *nearest = malloc(WORK_PIXELS * sizeof *nearest);
    uint8_t *wall = malloc(WORK_PIXELS), *marked = malloc(WORK_PIXELS);
    double *numbers = NULL;
    bool done = false;
    if (!all || !piece || !nearest || !wall || !marked) goto end;
#define PICTURE(name) (all + (size_t)(name) * WORK_PIXELS)
    float *light = PICTURE(LIGHT), *smoothed = PICTURE(SMOOTH), *dark = PICTURE(DARK), *grain = PICTURE(GRAIN);
    float *red = PICTURE(RED), *green = PICTURE(GREEN), *grey = PICTURE(GREY), *leafy = PICTURE(LEAFY);
    float *place = PICTURE(PLACE), *wide = PICTURE(WIDE), *result = PICTURE(RESULT), *edge = PICTURE(EDGE);
    float *room = PICTURE(ROOM);
#undef PICTURE

    // Brightness, shares of red and green, how grey, how leafy.
    double light_mean = 0, grey_mean = 0, leafy_mean = 0;
    for (int i = 0; i < WORK_PIXELS; i++) {
        int x = (i % WORK_SIZE + HEIGHT_SIZE - BORDER) % HEIGHT_SIZE;
        int y = (i / WORK_SIZE + HEIGHT_SIZE - BORDER) % HEIGHT_SIZE;
        const uint8_t *p = pixels + (y * HEIGHT_SIZE + x) * 4;
        float r = p[0] / 255.f, g = p[1] / 255.f, b = p[2] / 255.f, sum = r + g + b + .06f;
        float most = fmaxf(fmaxf(r, g), b), least = fminf(fminf(r, g), b);
        light[i] = smoothed[i] = log2f(.3f * r + .59f * g + .11f * b + .02f);
        red[i] = r / sum;
        green[i] = g / sum;
        grey[i] = -(most - least) / (most + .05f);
        leafy[i] = green[i] - fmaxf(red[i], 1 - red[i] - green[i]);
        light_mean += light[i] / WORK_PIXELS;
        grey_mean += grey[i] / WORK_PIXELS;
        leafy_mean += leafy[i] / WORK_PIXELS;
    }

    // Walls: edges of the smoothed picture, and lines darker than what is around them.
    smooth_inside(smoothed, 7, .03f, room);
    smooth_inside(smoothed, 11, .02f, room);
    for (int i = 0; i < WORK_PIXELS; i++) {
        int x = i % WORK_SIZE, y = i - x;
        int left = (x + WORK_SIZE - 1) % WORK_SIZE, right = (x + 1) % WORK_SIZE;
        int above = (y + WORK_PIXELS - WORK_SIZE) % WORK_PIXELS, below = (y + WORK_SIZE) % WORK_PIXELS;
        const float *s = smoothed;
        float across = s[above + right] + 2 * s[y + right] + s[below + right]
                     - s[above + left] - 2 * s[y + left] - s[below + left];
        float down = s[below + left] + 2 * s[below + x] + s[below + right]
                   - s[above + left] - 2 * s[above + x] - s[above + right];
        edge[i] = hypotf(across, down) / 8;
    }
    smooth(light, dark, 9, room);
    smooth(light, wide, 1, room);
    for (int i = 0; i < WORK_PIXELS; i++) dark[i] = fmaxf(dark[i] - wide[i], 0);
    float much_edge = value_at(edge, WORK_PIXELS, .9f), much_dark = value_at(dark, WORK_PIXELS, .9f);
    for (int i = 0; i < WORK_PIXELS; i++) {
        wall[i] = limit(edge[i] / much_edge, 0, 1.5f) * .7f + limit(dark[i] / much_dark, 0, 1.5f) * .8f > .62f;
    }
    drop_specks(wall, 45, piece);

    // Pieces: what is some way from every wall, grown back to the walls. to_wall is kept in "edge".
    float *to_wall = edge;
    find_nearest(wall, nearest);
    for (int i = 0; i < WORK_PIXELS; i++) {
        int x = nearest[i] % WORK_SIZE - i % WORK_SIZE, y = nearest[i] / WORK_SIZE - i / WORK_SIZE;
        to_wall[i] = nearest[i] < 0 ? WORK_SIZE : sqrtf((float)(x * x + y * y));
        marked[i] = to_wall[i] > 3.2f;
    }
    int count = number_pieces(marked, piece, false);
    find_nearest(marked, nearest);
    for (int i = 0; i < WORK_PIXELS; i++) {  // (a wall belongs to none; "marked" pixels keep their number)
        if (!marked[i]) piece[i] = nearest[i] < 0 ? 0 : -piece[nearest[i]];
    }
    for (int i = 0; i < WORK_PIXELS; i++) piece[i] = wall[i] ? 0 : abs(piece[i]);

    // What sets each piece apart from the ground around it: brightness and tone. How grainy and how leafy it is.
    size_t per_piece = (size_t)count + 1;
    numbers = calloc(per_piece * 7, sizeof *numbers);
    if (!numbers) goto end;
    double *size = numbers, *stone = numbers + per_piece, *apart = numbers + 2 * per_piece;
    double *own_grain = numbers + 3 * per_piece, *own_leaf = numbers + 4 * per_piece;
    double *inside = numbers + 5 * per_piece, *around = numbers + 6 * per_piece;
    for (int i = 0; i < WORK_PIXELS; i++) size[piece[i]]++;
    const float *looks[3] = {light, red, green};
    for (int k = 0; k < 3; k++) {
        float weight = k ? 7 : .35f;
        smooth(looks[k], wide, 34, room);
        mean_of_pieces(looks[k], piece, count, inside);
        mean_of_pieces(wide, piece, count, around);
        for (int n = 1; n <= count; n++) apart[n] += pow((inside[n] - around[n]) * weight, 2);
    }
    smooth(light, grain, 1.6f, room);
    for (int i = 0; i < WORK_PIXELS; i++) grain[i] = fabsf(light[i] - grain[i]);
    mean_of_pieces(grain, piece, count, own_grain);
    mean_of_pieces(leafy, piece, count, own_leaf);
    int big = 0;
    for (int n = 1; n <= count; n++) {
        if (size[n] > 60) wide[big++] = (float)own_grain[n];
    }
    float usual_grain = big ? fmaxf(value_at(wide, big, .5f), 1e-4f) : 1;
    const float whole = HEIGHT_SIZE * HEIGHT_SIZE;
    for (int n = 1; n <= count; n++) {
        float leaf = limit(((float)own_leaf[n] - .01f) / .05f, 0, 1);
        stone[n] = limit((sqrtf((float)apart[n]) - .09f) / .16f, 0, 1)
                 * limit(1.9f - (float)own_grain[n] / usual_grain, .15f, 1) * (1 - leaf)
                 * limit(((float)size[n] - 25) / 60, 0, 1)
                 * limit((.3f * whole - (float)size[n]) / (.15f * whole), 0, 1);
    }

    // The same for each place by itself, which also finds stones whose edge has gaps: greyer, less leafy or brighter
    // than far around, and calm.
    const float *signs[3] = {grey, leafy, light};
    const double means[3] = {grey_mean, leafy_mean, light_mean};
    memset(place, 0, WORK_PIXELS * sizeof *place);
    for (int k = 0; k < 3; k++) {
        smooth(signs[k], wide, 40, room);
        const float *here = k == 2 ? smoothed : signs[k];
        float weight = k == 0 ? 3.2f : k == 1 ? (leafy_mean > -.03 ? -9 : 0) : .45f;
        for (int i = 0; i < WORK_PIXELS; i++) place[i] += weight * (here[i] - .5f * wide[i] - .5f * (float)means[k]);
    }
    smooth_inside(place, 7, .01f, room);
    smooth_inside(place, 9, .01f, room);
    smooth(grain, grain, 3, room);
    usual_grain = fmaxf(value_at(grain, WORK_PIXELS, .5f), 1e-4f);
    for (int i = 0; i < WORK_PIXELS; i++) {
        place[i] = limit((place[i] - .22f) / .35f, 0, 1) * limit(1.5f - grain[i] / usual_grain * .6f, .1f, 1)
                 * (1 - limit((leafy[i] + .005f) / .04f, 0, 1));
        marked[i] = place[i] > .3f;
    }
    drop_specks(marked, 60, nearest);
    for (int i = 0; i < WORK_PIXELS; i++) place[i] *= marked[i] ? 1 : .3f;
    smooth_inside(place, 5, .02f, room);

    // Together: only stones rise, with round rims, the very big ones a little less. Earth and cracks stay level.
    for (int i = 0; i < WORK_PIXELS; i++) {
        float rim = 1 - expf(-powf(to_wall[i] / 4.5f, 1.5f));
        float low = 1 - .3f * limit((to_wall[i] - 15) / 30, 0, 1);
        result[i] = wall[i] ? 0 : fmaxf((float)stone[piece[i]], place[i]) * rim * low;
    }
    smooth(result, grain, 1.3f, room);
    smooth(result, wide, 2.6f, room);
    for (int i = 0; i < HEIGHT_SIZE * HEIGHT_SIZE; i++) {
        int from = (i / HEIGHT_SIZE + BORDER) * WORK_SIZE + i % HEIGHT_SIZE + BORDER;
        heights[i] = (uint8_t)(limit(.35f * grain[from] + .65f * wide[from], 0, 1) * 255 + .5f);
    }
    done = true;
end:
    free(all);
    free(piece);
    free(nearest);
    free(wall);
    free(marked);
    free(numbers);
    return done;
}
