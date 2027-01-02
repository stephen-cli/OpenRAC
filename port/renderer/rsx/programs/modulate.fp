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
#   texcoord[7]  the part seen's: times w, where the pixel is in the target (0 to 1) and its
#                depth there
#
# The part seen (a line ending in "#@seen") is the depth test of a draw into a target without
# a depth buffer (README.md, "The effects' quads at a smaller size"): texture[1] is the depth
# buffer the draw is tested by, whose unit compares what it samples with texcoord[7]'s depth
# and gives 1 where the pixel is seen and 0 where it is hidden, or between the two on an
# edge. a is multiplied by that.
# The part weight (a line ending in "#@weight") is direct.fp's source weight 0, y, 0, 0 where y
# is texcoord[6].z: rgb = rgb a y.
MOV R1, fragment.texcoord[0];
TEX R2, R1, texture[0], 2D;
MOV R7, fragment.color;
MUL R3, R7, R2;
MOV R8, fragment.texcoord[1];
MUL_SAT R4, R3, R8;
MOV R5, fragment.texcoord[7]; #@seen
RCP R6.w, R5.w; #@seen
MUL R5.xyz, R5, R6.w; #@seen
TEX R6, R5, texture[1], 2D; #@seen
MUL R4.w, R4.w, R6.x; #@seen
MOV R13, fragment.texcoord[6]; #@weight
MUL R4.w, R4.w, R13.z; #@weight
MUL_SAT R4.xyz, R4, R4.w; #@weight
MOV result.color, R4;
END
