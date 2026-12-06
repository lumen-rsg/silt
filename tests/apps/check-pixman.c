#include <pixman.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char* msg) {
    if (!cond) {
        fprintf(stderr, "check-pixman: FAIL %s\n", msg);
        exit(1);
    }
}

int main(void) {
    check(pixman_version() == PIXMAN_VERSION, "version_int");
    check(strcmp(pixman_version_string(), "0.44.2") == 0, "version_str");

    pixman_region32_t r1, r2, r_union, r_sub;
    pixman_region32_init_rect(&r1, 0, 0, 10, 10);
    pixman_region32_init_rect(&r2, 5, 5, 10, 10);
    pixman_region32_init(&r_union);
    pixman_region32_init(&r_sub);

    check(pixman_region32_union(&r_union, &r1, &r2) != 0, "region_union");
    check(pixman_region32_contains_point(&r_union, 12, 12, NULL) != 0, "region_pt_in");
    check(pixman_region32_subtract(&r_sub, &r1, &r2) != 0, "region_sub");
    check(pixman_region32_contains_point(&r_sub, 2, 2, NULL) != 0, "region_sub_in");
    check(pixman_region32_contains_point(&r_sub, 7, 7, NULL) == 0, "region_sub_out");

    pixman_region32_translate(&r_sub, 20, 20);
    check(pixman_region32_contains_point(&r_sub, 22, 22, NULL) != 0, "region_translate");

    pixman_region32_fini(&r1);
    pixman_region32_fini(&r2);
    pixman_region32_fini(&r_union);
    pixman_region32_fini(&r_sub);

    uint32_t src_buf[4 * 4];
    uint32_t dst_buf[4 * 4];
    for (int i = 0; i < 16; i++) {
        src_buf[i] = 0x80800000U; // 50% alpha red (premultiplied: a=0x80, r=0x80)
        dst_buf[i] = 0xFF0000FFU; // opaque blue
    }
    pixman_image_t* src = pixman_image_create_bits(
        PIXMAN_a8r8g8b8, 4, 4, src_buf, 4 * 4);
    pixman_image_t* dst = pixman_image_create_bits(
        PIXMAN_a8r8g8b8, 4, 4, dst_buf, 4 * 4);
    check(src != NULL && dst != NULL, "image_create");

    pixman_image_composite32(
        PIXMAN_OP_OVER, src, NULL, dst, 0, 0, 0, 0, 0, 0, 4, 4);
    uint32_t blended = dst_buf[0];
    uint8_t r = (uint8_t)((blended >> 16) & 0xFFU);
    uint8_t b = (uint8_t)(blended & 0xFFU);
    check(r >= 0x7E && r <= 0x82 && b >= 0x7D && b <= 0x82, "op_over_blend");

    pixman_image_composite32(
        PIXMAN_OP_SRC, src, NULL, dst, 0, 0, 0, 0, 0, 0, 4, 4);
    check(dst_buf[0] == 0x80800000U, "op_src_copy");

    pixman_color_t fill_col = { .red = 0x0000, .green = 0xFFFF, .blue = 0x0000, .alpha = 0xFFFF };
    pixman_image_t* solid = pixman_image_create_solid_fill(&fill_col);
    check(solid != NULL, "solid_fill");
    pixman_transform_t xform;
    pixman_transform_init_scale(&xform, pixman_int_to_fixed(2), pixman_int_to_fixed(2));
    check(pixman_image_set_transform(solid, &xform) != 0, "set_transform");
    check(pixman_image_set_filter(solid, PIXMAN_FILTER_BILINEAR, NULL, 0) != 0, "set_filter");
    pixman_image_composite32(
        PIXMAN_OP_SRC, solid, NULL, dst, 0, 0, 0, 0, 0, 0, 4, 4);
    check(dst_buf[0] == 0xFF00FF00U, "solid_transform");

    pixman_image_unref(solid);
    pixman_image_unref(src);
    pixman_image_unref(dst);

    printf("check-pixman: PASS\n");
    return 0;
}
