/* SPDX-License-Identifier: GPL-3.0-or-later */
/* func_0020ED48 (refresh_moby_spatial_bounds), the moby transform update every moby gets after its
 * own update: the decompilation's candidate (nonmatching/game/func_0020ED48.c) with each local
 * array written as its numbers by name. The translation keeps a local array in game memory
 * (hostgen's lower.py: the game may pass its address around), where every element is a store and
 * a load the PS3's processor waits for; these never leave the function, and a local by name stays
 * the host's. The sums are the candidate's, each in its order.
 *
 * Rows: from the Euler angles at moby+0x40 (sin/cos of each angle, then Rx, Ry, Rz applied to the
 * identity), or the stored rows when flag 0x100 is set; flag 0x8000 negates row 1. The rows go to
 * 0xC0/0xD0/0xE0 and the transformed extent to 0x0. Grid cells of that extent, packed as bytes,
 * are compared with moby+0xA0; a change inside the cell range calls func_0020EA70 with the packed
 * word. The vector at 0xF0 is the sequence's first vector, blended from the previous sequence by
 * moby+0x54 when the sequence changes (seq 0xFF reads the D_001B2F80 slot at moby+0x50). */
extern void transform_grid(void *, int) __asm__("func_0020EA70");
extern char transform_snapshots[] __asm__("D_001B2F80");

/* The VU0 program's sine of an angle within a turn. */
static float transform_sine(float x) {
    float pi = 3.1415925f;
    float npi = -3.1415925f;
    float fm = (pi - x) < x ? (pi - x) : x;
    float g = npi - x;
    float x2, x3, x5, x7, x9, acc;
    fm = g > fm ? g : fm;
    x2 = fm * fm;
    x3 = fm * x2;
    x5 = x3 * x2;
    x7 = x5 * x2;
    x9 = x7 * x2;
    acc = fm * 1.0f;
    acc = acc + x3 * -0.166666567f;
    acc = acc + x5 * 0.0083330255f;
    acc = acc + x7 * -0.000198074107f;
    return acc + x9 * 2.60188699e-6f;
}

/* A row times the rotation whose rows are y0, y1 and y2, all four numbers before any is kept. */
#define TRANSFORM_ROW(r0, r1, r2, r3)                  \
    do {                                               \
        float n0 = ((y00 * r0 + y10 * r1) + y20 * r2); \
        float n1 = ((y01 * r0 + y11 * r1) + y21 * r2); \
        float n2 = ((y02 * r0 + y12 * r1) + y22 * r2); \
        float n3 = ((y03 * r0 + y13 * r1) + y23 * r2); \
        r0 = n0;                                       \
        r1 = n1;                                       \
        r2 = n2;                                       \
        r3 = n3;                                       \
    } while (0)

void func_0020ED48(void *mp)
{
    char *m = (char *)mp;
    signed char st = *(signed char *)(m + 0x20);
    unsigned short flags;
    unsigned char seq, prev, u71;
    char *cls;
    float scale, t;
    float a0, a1, a2;
    float r00, r01, r02, r03, r10, r11, r12, r13, r20, r21, r22, r23;
    float cur0, cur1, cur2, cur3;
    float P0, P1, P2, P3;
    float q0, q1, q2;
    float tt;
    float *s, *ap;
    int i;

    if (st < 0) {
        return;
    }
    flags = *(unsigned short *)(m + 0x34);
    cls = *(char **)(m + 0x24);
    seq = *(unsigned char *)(m + 0x52);
    prev = *(unsigned char *)(m + 0x53);
    scale = *(float *)(m + 0x2C);

    if (flags & 0x100) {
        r00 = ((float *)(m + 0xC0))[0]; r01 = ((float *)(m + 0xC0))[1];
        r02 = ((float *)(m + 0xC0))[2]; r03 = ((float *)(m + 0xC0))[3];
        r10 = ((float *)(m + 0xD0))[0]; r11 = ((float *)(m + 0xD0))[1];
        r12 = ((float *)(m + 0xD0))[2]; r13 = ((float *)(m + 0xD0))[3];
        r20 = ((float *)(m + 0xE0))[0]; r21 = ((float *)(m + 0xE0))[1];
        r22 = ((float *)(m + 0xE0))[2]; r23 = ((float *)(m + 0xE0))[3];
    } else {
        r00 = 1.0f; r01 = 0.0f; r02 = 0.0f; r03 = 0.0f;
        r10 = 0.0f; r11 = 1.0f; r12 = 0.0f; r13 = 0.0f;
        r20 = 0.0f; r21 = 0.0f; r22 = 1.0f; r23 = 0.0f;
        a0 = ((float *)(m + 0x40))[0] + 0.0f;
        a1 = ((float *)(m + 0x40))[1] + 0.0f;
        a2 = ((float *)(m + 0x40))[2] + 0.0f;
        for (i = 0; i < 3; i++) {
            float y00, y01, y02, y03, y10, y11, y12, y13, y20, y21, y22, y23;
            float sn, cs;
            float angle = i == 0 ? a0 : i == 1 ? a1 : a2;
            if (angle == 0.0f) {
                continue;
            }
            sn = transform_sine(angle);
            cs = transform_sine(angle + 1.57079625f);
            if (i == 0) {
                r10 = 0.0f; r11 = cs; r12 = sn; r13 = 0.0f;
                r20 = 0.0f; r21 = 0.0f - sn; r22 = cs; r23 = 0.0f;
                continue;
            }
            if (i == 1) {
                y00 = cs; y01 = 0.0f; y02 = 0.0f - sn; y03 = 0.0f;
                y10 = 0.0f; y11 = 1.0f; y12 = 0.0f; y13 = 0.0f;
                y20 = sn; y21 = 0.0f; y22 = cs; y23 = 0.0f;
            } else {
                y00 = cs; y01 = sn; y02 = 0.0f; y03 = 0.0f;
                y10 = 0.0f - sn; y11 = cs; y12 = 0.0f; y13 = 0.0f;
                y20 = 0.0f; y21 = 0.0f; y22 = 1.0f; y23 = 0.0f;
            }
            TRANSFORM_ROW(r00, r01, r02, r03);
            TRANSFORM_ROW(r10, r11, r12, r13);
            TRANSFORM_ROW(r20, r21, r22, r23);
        }
    }

    u71 = *(unsigned char *)(m + 0x71);
    if (seq != prev) {
        if (seq == 0xFF) {
            s = (float *)(transform_snapshots + *(unsigned char *)(m + 0x50) * 16);
        } else {
            s = *(float **)(cls + 0x48 + seq * 4);
        }
        ap = *(float **)(cls + 0x48 + prev * 4);
        t = *(float *)(m + 0x54);
        cur0 = (ap[0] * t + s[0]) - s[0] * t;
        cur1 = (ap[1] * t + s[1]) - s[1] * t;
        cur2 = (ap[2] * t + s[2]) - s[2] * t;
        cur3 = (ap[3] * t + s[3]) - s[3] * t;
    } else if (seq != u71) {
        s = *(float **)(cls + 0x48 + seq * 4);
        *(unsigned char *)(m + 0x71) = seq;
        cur0 = s[0];
        ((float *)(m + 0xF0))[0] = s[0];
        cur1 = s[1];
        ((float *)(m + 0xF0))[1] = s[1];
        cur2 = s[2];
        ((float *)(m + 0xF0))[2] = s[2];
        cur3 = s[3];
        ((float *)(m + 0xF0))[3] = s[3];
    } else {
        cur0 = ((float *)(m + 0xF0))[0];
        cur1 = ((float *)(m + 0xF0))[1];
        cur2 = ((float *)(m + 0xF0))[2];
        cur3 = ((float *)(m + 0xF0))[3];
    }

    if (flags & 0x8000) {
        r10 = 0.0f - r10;
        r11 = 0.0f - r11;
        r12 = 0.0f - r12;
    }
    ((float *)(m + 0xC0))[0] = r00; ((float *)(m + 0xC0))[1] = r01;
    ((float *)(m + 0xC0))[2] = r02; ((float *)(m + 0xC0))[3] = r03;
    ((float *)(m + 0xD0))[0] = r10; ((float *)(m + 0xD0))[1] = r11;
    ((float *)(m + 0xD0))[2] = r12; ((float *)(m + 0xD0))[3] = r13;
    ((float *)(m + 0xE0))[0] = r20; ((float *)(m + 0xE0))[1] = r21;
    ((float *)(m + 0xE0))[2] = r22; ((float *)(m + 0xE0))[3] = r23;

    P0 = cur0 * scale;
    P1 = cur1 * scale;
    P2 = cur2 * scale;
    P3 = cur3 * scale;
    tt = r00 * P0;
    tt = tt + r10 * P1;
    tt = tt + r20 * P2;
    q0 = tt + ((float *)(m + 0x10))[0] * 1024.0f;
    tt = r01 * P0;
    tt = tt + r11 * P1;
    tt = tt + r21 * P2;
    q1 = tt + ((float *)(m + 0x10))[1] * 1024.0f;
    tt = r02 * P0;
    tt = tt + r12 * P1;
    tt = tt + r22 * P2;
    q2 = tt + ((float *)(m + 0x10))[2] * 1024.0f;
    ((float *)m)[0] = q0;
    ((float *)m)[1] = q1;
    ((float *)m)[2] = q2;
    ((float *)m)[3] = P3;

    *(unsigned short *)(m + 0xA8) = (unsigned short)(*(unsigned short *)(m + 0xA8) + 1);
    if (*(int *)(m + 0x94) == 0) {
        return;
    }

    {
        int X = (int)q0;
        int Y = (int)q1;
        int W = (int)P3;
        int b0 = ((int)((unsigned)X - (unsigned)W)) >> 14;
        int b1 = ((int)((unsigned)Y - (unsigned)W)) >> 14;
        int b2 = ((int)((unsigned)X + (unsigned)W)) >> 14;
        int b3 = ((int)((unsigned)Y + (unsigned)W)) >> 14;
        unsigned int pk = ((unsigned)b0 & 0xFF) | (((unsigned)b1 & 0xFF) << 8)
                        | (((unsigned)b2 & 0xFF) << 16) | (((unsigned)b3 & 0xFF) << 24);

        if ((unsigned long)(long)*(int *)(m + 0xA0) == (unsigned long)pk) {
            return;
        }
        if (pk & 0xC0C0) {
            return;
        }
        transform_grid(mp, (int)pk);
    }
}
