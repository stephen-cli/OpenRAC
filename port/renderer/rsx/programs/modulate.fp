!!ARBfp1.0
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
#
# What direct.fp writes for an effect.vp draw whose texture function is MODULATE with the
# texture's alpha, without fog or an alpha test (rsxgl_draw.cpp, effect_fragment): the quads of
# an explosion, which cover the picture many times over. Seven instructions for direct.fp's
# nineteen: the RSX fills a pixel the faster the shorter its program (README.md, "Fragment
# programs by their parts"). effect.vp's q is 1, so s and t are not divided.
#
#   color        the vertex colour c
#   texcoord[0]  s, t
#   texcoord[1]  what c t is multiplied by: direct.fp's texcoord[1].x for rgb; for a its
#                texcoord[2].x, and without the part below its texcoord[6].z as well (alpha is
#                cut off at 1 once, here, where direct.fp's is cut off again as it is written)
#   texcoord[6]  z: what a is multiplied by on its way out
#
# The part weight (a line ending in "#@weight") is direct.fp's source weight 0, y, 0, 0 where y
# is texcoord[6].z: rgb = rgb a y.
MOV R1, fragment.texcoord[0];
TEX R2, R1, texture[0], 2D;
MOV R7, fragment.color;
MUL R3, R7, R2;
MOV R8, fragment.texcoord[1];
MUL_SAT R4, R3, R8;
MOV R13, fragment.texcoord[6]; #@weight
MUL R4.w, R4.w, R13.z; #@weight
MUL_SAT R4.xyz, R4, R4.w; #@weight
MOV result.color, R4;
END
