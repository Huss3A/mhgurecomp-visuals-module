// bc7.c.inc: reads BC7 blocks (4 x 4 pixels in 16 bytes), the format many HD texture packs use. Included by plant.c.inc.
//
// A block has 1 to 3 pairs of colours, and for each pixel an index that mixes the two colours of its pair. Which pixel
// takes which pair is one of 64 fixed patterns.

// One bit per pixel: the first or the second pair.
static const uint16_t two_parts[64] = {
    0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800,
    0xFFE8, 0xFF00, 0xFFF0, 0xF000, 0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE,
    0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C, 0xAAAA, 0xF0F0, 0x5A5A, 0x33CC,
    0x3C3C, 0x55AA, 0x9696, 0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
    0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718,
    0xCCF0, 0x0FCC, 0x7744, 0xEE22,
};
// Two bits per pixel: the first, second or third pair.
static const uint32_t three_parts[64] = {
    0xAA685050, 0x6A5A5040, 0x5A5A4200, 0x5450A0A8, 0xA5A50000, 0xA0A05050, 0x5555A0A0, 0x5A5A5050,
    0xAA550000, 0xAA555500, 0xAAAA5500, 0x90909090, 0x94949494, 0xA4A4A4A4, 0xA9A59450, 0x2A0A4250,
    0xA5945040, 0x0A425054, 0xA5A5A500, 0x55A0A0A0, 0xA8A85454, 0x6A6A4040, 0xA4A45000, 0x1A1A0500,
    0x0050A4A4, 0xAAA59090, 0x14696914, 0x69691400, 0xA08585A0, 0xAA821414, 0x50A4A450, 0x6A5A0200,
    0xA9A58000, 0x5090A0A8, 0xA8A09050, 0x24242424, 0x00AA5500, 0x24924924, 0x24499224, 0x50A50A50,
    0x500AA550, 0xAAAA4444, 0x66660000, 0xA5A0A5A0, 0x50A050A0, 0x69286928, 0x44AAAA44, 0x66666600,
    0xAA444444, 0x54A854A8, 0x95809580, 0x96969600, 0xA85454A8, 0x80959580, 0xAA141414, 0x96960000,
    0xAAAA1414, 0xA05050A0, 0xA0A5A5A0, 0x96000000, 0x40804080, 0xA9A8A9A8, 0xAAAAAA44, 0x2A4A5254,
};
// The pixel whose index has one bit less, for the pairs after the first (for the first it is always pixel 0). With three
// pairs: the second one's in the low four bits, the third one's in the high four.
static const uint8_t short_of_two[64] = {
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
    15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15,
};
static const uint8_t short_of_three[64] = {
    0xF3, 0x83, 0x8F, 0x3F, 0xF8, 0xF3, 0x3F, 0x8F, 0xF8, 0xF8, 0xF6, 0xF6, 0xF6, 0xF5, 0xF3, 0x83,
    0xF3, 0x83, 0xF8, 0x3F, 0xF3, 0x83, 0xF6, 0x8A, 0x35, 0xF8, 0x68, 0xA6, 0xF8, 0xF5, 0xAF, 0x8F,
    0xF8, 0x3F, 0xF3, 0xA5, 0xA6, 0x8A, 0x98, 0xAF, 0x6F, 0xF3, 0x8F, 0xF5, 0x3F, 0x6F, 0x6F, 0x8F,
    0xF3, 0x3F, 0xF5, 0xF5, 0xF5, 0xF8, 0xF5, 0xFA, 0xF5, 0xFA, 0xF8, 0xFD, 0x3F, 0xFC, 0xF3, 0x83,
};

typedef struct {
    const uint8_t *bytes;
    int at;
} Bits;
static int take_bits(Bits *bits, int count) {
    int value = 0;
    for (int i = 0; i < count; i++, bits->at++) value |= (bits->bytes[bits->at >> 3] >> (bits->at & 7) & 1) << i;
    return value;
}
static int mix_bc7(int first, int second, int index, int index_bits) {
    static const uint8_t weights[3][16] = {
        {0, 21, 43, 64},
        {0, 9, 18, 27, 37, 46, 55, 64},
        {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64},
    };
    int weight = weights[index_bits - 2][index];
    return ((64 - weight) * first + weight * second + 32) >> 6;
}

static void unpack_bc7(const uint8_t *block, uint8_t out[16][4]) {
    // For each of the 8 kinds of block: how many pairs, and how many bits everything takes.
    static const struct {
        uint8_t pairs, pattern, rotation, swap, colour, opacity;
        uint8_t shared;  // one more bit for each colour (1) or for each pair (2)
        uint8_t index, second_index;
    } kinds[8] = {
        {3, 4, 0, 0, 4, 0, 1, 3, 0}, {2, 6, 0, 0, 6, 0, 2, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 2, 0}, {2, 6, 0, 0, 7, 0, 1, 2, 0},
        {1, 0, 2, 1, 5, 6, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 2, 2}, {1, 0, 0, 0, 7, 7, 1, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 2, 0},
    };
    int number = 0;
    while (number < 8 && !(block[0] >> number & 1)) number++;
    if (number == 8) {  // not a valid block
        memset(out, 0, 16 * 4);
        return;
    }
    Bits bits = {block, number + 1};
    int pairs = kinds[number].pairs;
    int pattern = take_bits(&bits, kinds[number].pattern);
    int rotation = take_bits(&bits, kinds[number].rotation);
    bool swap = take_bits(&bits, kinds[number].swap);

    int ends[6][4];  // two for each pair
    for (int c = 0; c < 4; c++) {
        int size = c < 3 ? kinds[number].colour : kinds[number].opacity;
        for (int i = 0; i < 2 * pairs; i++) ends[i][c] = take_bits(&bits, size);
    }
    int shared[6] = {0};
    for (int i = 0; i < 2 * pairs; i++) {
        if (kinds[number].shared == 1 || (kinds[number].shared == 2 && i % 2 == 0)) shared[i] = take_bits(&bits, 1);
        else if (kinds[number].shared == 2) shared[i] = shared[i - 1];
    }
    for (int i = 0; i < 2 * pairs; i++) {
        for (int c = 0; c < 4; c++) {
            int size = c < 3 ? kinds[number].colour : kinds[number].opacity;
            if (!size) {
                ends[i][c] = 255;
                continue;
            }
            if (kinds[number].shared) ends[i][c] = ends[i][c] << 1 | shared[i], size++;
            ends[i][c] = ends[i][c] << (8 - size) | ends[i][c] >> (2 * size - 8);
        }
    }

    uint8_t pair[16], index[16], second_index[16];
    for (int i = 0; i < 16; i++) {
        pair[i] = (uint8_t)(pairs == 2 ? two_parts[pattern] >> i & 1 : pairs == 3 ? three_parts[pattern] >> 2 * i & 3 : 0);
        bool is_short = i == 0 || (pairs == 2 && i == short_of_two[pattern]) ||
                        (pairs == 3 && (i == (short_of_three[pattern] & 15) || i == short_of_three[pattern] >> 4));
        index[i] = (uint8_t)take_bits(&bits, kinds[number].index - is_short);
    }
    int second_bits = kinds[number].second_index;
    for (int i = 0; second_bits && i < 16; i++) second_index[i] = (uint8_t)take_bits(&bits, second_bits - (i == 0));

    for (int i = 0; i < 16; i++) {
        const int *first = ends[2 * pair[i]], *second = ends[2 * pair[i] + 1];
        for (int c = 0; c < 4; c++) {
            bool from_second = second_bits && (c == 3) != swap;
            out[i][c] = (uint8_t)mix_bc7(first[c], second[c], from_second ? second_index[i] : index[i],
                                         from_second ? second_bits : kinds[number].index);
        }
        if (rotation) {  // opacity changed places with a colour
            uint8_t opacity = out[i][3];
            out[i][3] = out[i][rotation - 1];
            out[i][rotation - 1] = opacity;
        }
    }
}
