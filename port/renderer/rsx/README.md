# renderer/rsx

The renderer's GL carried out with the PlayStation 3's RSX, through
PSL1GHT's `librsx`: library `openrac_renderer_rsx`, built for the console
alone ([cmake/Window.cmake](../../cmake/Window.cmake)). It is to the RSX
what [renderer/vulkan](../vulkan/README.md) is to Vulkan: the window opens
it for `GlApi::Rsx` (`platform/window.h`) and hands its `get_proc` to
`gl::load`, so the renderer calls it as it calls any OpenGL, by the
function pointers of `renderer/gl/gl.h`.

| File | What |
|---|---|
| `rsxgl.h` | `open`, `close`, `present`, `get_proc`, the picture's size |
| `rsxgl.cpp` | the display (the console's video mode, three colour buffers and a depth buffer in RSX memory, the flip), GL's questions about the context, the RSX's state that GL has no say in (alpha test, stencil, logic op, antialiasing control: off, said once at the start), the table of every GL function `gl::load` asks for |
| `rsxgl_internal.h` | GL's objects and state as the layer keeps them |
| `rsxgl_objects.cpp` | RSX memory and the only functions that read and write it, textures and renderbuffers in it, buffers, vertex arrays, samplers, framebuffers, shaders, programs and their uniforms |
| `rsxgl_draw.cpp` | what reaches the RSX: the surface drawn into, GL's state, the programs and their numbers, draws, clears, copies, the read-back |
| `programs/` | the RSX's programs, in the assembly PSL1GHT's `cgcomp -a` takes (which needs no Cg toolkit), and `embed.cmake`, which makes arrays of bytes of the assembled ones (`rsx_programs.h` in the build directory) |

The layer is checked by its pictures in
[tools/ps3/rsxgl-test](../../tools/ps3/rsxgl-test/README.md), a console
program of 124 checks that RPCS3 starts in seconds: a change here is run
there before the game.

## Programs

Nothing is compiled on the console: `glCompileShader` and `glLinkProgram`
succeed at once, and a GL program is carried out by the RSX program made
ahead of time for it. The layer knows which by a line in the GLSL of both
stages (`rsx-program: direct` in `shaders/direct.vert` and `direct.frag`;
a pair may name a program in each, as `effect.vert` with `direct.frag`).
A program without one links too, and its draws are left out: the picture
is what the programs written so far draw. The log says once why draws
are left out (no RSX program, a pass the RSX program has not yet, a
vertex array or indices the RSX cannot read).

| GL program | RSX program | Draws |
|---|---|---|
| `renderer/shaders/direct.vert`, `direct.frag` | `programs/direct.vp`, `direct.fp` | the 2D path: menus, the HUD, text, fades; and the layer's own copies between framebuffers |
| `viewer/shaders/sky.vert`, `sky.frag` | `programs/sky.vp`, `sky.fp` | the sky's shells |
| `viewer/shaders/mesh.vert`, `mesh.frag` | `programs/mesh.vp`, `mesh.fp` | the level as stored: terrain, ties, shrubs, in the solid and the translucent pass |
| the same, where its `skinning` or a pass of the mobys is set | `programs/moby.vp`, `mesh.fp` | the live mobys, skinned and lit as MobyProc lights them: their solid faces, glow faces, the blended ones, the metal packets |
| `renderer/shaders/effect.vert`, `direct.frag` | `programs/effect.vp`, `direct.fp` or `modulate.fp` | the effect renderer's strips and quads: smoke, fire, glows, particles |

A program's uniforms are kept by name in slots of four numbers (a matrix
four slots, an array a slot an element; `rsxgl_objects.cpp` has each
kind's names), and a draw makes the RSX program's constants of them.

`direct.frag` branches on its uniforms (the chip's four texture
functions, fog, the alpha test's six comparisons, the blend's source
weight). `direct.fp` has no branch: each choice is a sum whose weights the
layer works out from the same uniforms for every draw (`direct_constants`),
and the parts a draw's weights make nothing of are left out of its program
("Fragment programs by their parts"). The weights reach the fragment program as
texture coordinates the vertex program copies from its constants. A vertex
program's constants travel in the command buffer with the draw; a fragment
program's are written into the program's own memory, which the RSX may
still be reading for an earlier draw.

A fragment program reads an interpolated input with `MOV` into a register
and with nothing else. `cgcomp` marks a `MUL`, a `DP2`, a `DP3`, a `DP4`, a
`DIV` or an `NRM` that reads one as not corrected for perspective (bit 31
of the instruction's last word), and the chip, as RPCS3, then hands that
instruction the input divided by the pixel's w: right where w is 1, the
2D path, and wrong for everything drawn in the world.
A compiled program's instructions and that bit can be read from its
`.fpo`: a 36-byte header (`rsxFragmentProgram`), then four words an
instruction, each with its halves exchanged.

Not in `direct.fp` yet: text drawn sharp from a distance field (a second
texture), and the texture packs' upscaled colours.

`mesh.fp` is made the same way (the cutout's two passes, the fog and the
alpha written are sums), and `mesh.vp` does what `mesh.vert` does for a
vertex drawn as stored. The GLSL reads a matrix and a tint for each
instance; the RSX has no instances, so an instanced draw is a draw for
each, with the constants the instance changes (nine: the matrix times the
view's, the depth's row, the tint, the normal's rotation) worked out by
the layer from the instance buffer and sent before it. The viewer's sun
is worked out at the vertex, not at the pixel as the GLSL has it.

A lit tie or shrub takes its colours from the light texture in the GLSL,
a texel for each of the instance's light slots. The RSX's vertex programs
read no such texture, so the layer gives each lit instance its colours as
a vertex attribute of its own (13, four bytes a vertex): the texel of the
vertex's slot for every vertex its draws name, written into RSX memory at
the instance's first draw (`light_stream`) and bound for each of its
draws. The stream is written again when its texels are (a relit tie), and
all of them go with the light texture or the vertices they were made of.
The layer keeps the texture's texels and each vertex's slot in main
memory for it: RSX memory is slow for the processor to read. As constants
(64 colours for every draw of an instance) they were some 2.7 MB of
commands a frame on Veldin. The streams are pieces of 256 KB blocks: the
RSX's allocator takes over half a millisecond a piece. An instance's
draws are a material each, so its stream grows to the vertices of them
all; the range one instance has shown is its model's, which the model's
next instance gets at once, and a piece outgrown goes to the next stream
of its size two frames on. Veldin's 1,388 lit instances take 2.7 MB. A
vertex with a slot gets no viewer's sun.

A shrub fading in at its draw distance is drawn among the blended mobys
(`LevelScene::add_shrub_effects`), by `moby.vp`: that program reads
attribute 13 the same way, and the layer binds a lit instance's stream
in the mobys' passes too. Without it a fading shrub had its stored
vertex colours until it was drawn whole, and changed colour there.

`effect.vp` is `effect.vert`: world positions through the camera, the
strip's fog line, and `direct.fp`'s numbers handed on as `direct.vp`
hands them.

`moby.vp` is the same GLSL for a live moby. The GLSL reads a moby's joint
matrices from a float texture and its lights from uniform arrays, by
numbers of the instance. An instance is a draw here, so the layer hands
both over as constants: the palette texture (RGBA32F) is kept in main
memory and never reaches the RSX, a draw sends its instance's joints as
three rows each from `c[32]`, and the vertex program reads them through
the address register (`c[A0.x + 32]`). The RSX has 468 constants: 145
joints, where Ratchet has 111, the most of the three levels looked at; a
moby with more is left out and the log says so. How many joints a draw
needs, and how many light slots a tie's or shrub's, comes from a number
kept for each vertex in main memory: one pass over the buffer, again
when the buffer is written, and the draw's indices read in main memory.
A level's renderer hands both over as it fills the buffers
(`glReadVertexArrayOPENRAC`, `gl.h`): the pass reads the vertices where
the renderer still has them, and the indices are read in the renderer's
own array, lent until the buffer is written again. A buffer nobody
handed over is read out of RSX memory at its first such draw, its
indices into a copy. A read of RSX memory
costs the processor some 80 ns a word, and a draw's own vertices read
there were half a millisecond a material at its first draw, again for
the terrain whenever its visible indices were made anew. The two
directional lights (two sets cross-faded), the point
light, the ambient and the glow colour are worked out for the instance
on the CPU. The joints' bytes reach the program as parts of 255.

The mobys' passes (`scene/moby_passes.h`) are the same pair with other
constants. A glow packet's faces are the glow pass's and are left out of
the solid pass, the others the reverse. The glow pass and the blended
mobys are drawn in two draws split at an alpha reference, as the GLSL
splits them; an added moby's colour is weighed by its alpha in the
fragment program, where the chip's alpha goes to about 2. The metal
packets take their texture coordinates from the normal as the camera sees
it, the chip's 0x70 as their colour and the shine their moby's distance
gives as their alpha, which the layer works out for the instance.

Not in the mesh programs yet: the terrain's point lights, the cut at the
picture's sides of a moby of the 2D layer.

Writing a program for `cgcomp -a`: registers are `R0` up, constants
`c[n]`, and the chip's limits are the author's to keep, since the
assembler does not report them. A fragment instruction reads one
interpolated input (it takes several and keeps the last: each input is
moved to a register first). An instruction the chip has none for is left
out without a word (`SUB`: an `ADD` of the negated operand). `R0` is the
colour written.

## What is carried out (2026-11-14)

Every function of `OPENRAC_GL_FUNCTIONS` and `OPENRAC_GL_DESKTOP_FUNCTIONS`
is answered, so `gl::load` finds nothing missing; the compute and
program-binary functions are not, and `gl::load` takes them as absent.
Carried out:

| GL | On the RSX |
|---|---|
| `glGetString`, `glGetIntegerv`, `glGetFloatv` | the layer's name ("4.1 OpenRAC on RSX": the desktop's GL to `gl::api()`), no extensions, a 4096 texture limit, one sample a pixel, the viewport |
| textures: `glTexImage2D`, `glTexSubImage2D`, `glTexParameteri`, samplers | A8R8G8B8 in RSX memory, one level or a chain (below), rows in GL's order, GL's RGBA bytes turned to the RSX's order on the way in; a depth format is 24-bit depth with stencil; a float format is held as eight bits a channel; any other format has no memory and samples white |
| renderbuffers | as textures; one sample a pixel whatever was asked |
| buffers: `glBufferData`, `glBufferSubData` | RSX memory, vertices and indices alike (the element buffer is the vertex array's). A buffer a draw of this frame read is not written in place, since that draw may still be queued: it takes new memory (kept contents for `glBufferSubData`) and the old is left to the draw, without a wait. A texture's writes wait for the RSX first when a queued draw uses the texture |
| vertex arrays | float attributes and normalised bytes, at GL's locations; of a vertex array's attributes the RSX is told those the bound program reads; an attribute with a divisor is one value an instance, read by the layer |
| uniforms: `glUniform1i` to `4f`, `glUniform4fv`, `glUniformMatrix4fv` | kept with the GL program, the RSX program's constants at a draw |
| framebuffers: attachments, `glBindFramebuffer`, `glCheckFramebufferStatus` | a colour texture and a depth texture or renderbuffer as the RSX's surface; every framebuffer is complete |
| state: viewport, scissor, depth test, function, mask and clamp, colour mask, blend (function, equation, colour), cull face, front face | the RSX's, told again before a draw when any of it changed |
| `glClear`, `glClearColor`, `glClearDepth` | `rsxClearSurface`, within the scissor, of what the masks let be written |
| `glDrawArrays`, `glDrawElements` and their instanced forms | with a program the layer has for the RSX; indices of 16 and 32 bits; an instance is a draw |
| `glBlitFramebuffer` | colour, from a framebuffer's texture: a textured rectangle drawn with the direct program, scaled and filtered as asked |
| `glCopyTexSubImage2D` | the RSX's own copy between two pieces of its memory (`rsxSetTransferImage`) |
| `glReadPixels` | `GL_RGBA` bytes or floats from the screen or a framebuffer's colour, read from memory once the RSX has caught up and been taken off that surface: the port's screenshots (`OPENRAC_SHOT`) work on the console |
| `glFinish` | waits for the RSX |

Answered and not carried out yet: stencil, depth copies between
framebuffers, float textures, compressed textures, uniform blocks.

## Mip chains

`glGenerateMipmap` makes a texture's chain on the CPU, each texel the
mean of the four above it, down to one texel. The levels follow one
another in one piece of RSX memory, every level with the first's pitch:
the RSX's layout of a texture that is not swizzled, so a chain takes
about twice its first level where a tight one takes a third more
(Veldin: 31 MiB of first levels). A texture with a chain takes GL's
filters between levels as the RSX's own, and the RSX chooses the level
from the texture coordinates' change across a pixel, as a desktop GPU
does for the same GL calls; a texture of one level takes such a filter
as the filter within the level. Levels are not uploaded one by one
(`glTexImage2D` of a level other than the first does nothing), and no
anisotropic filter is asked for. Seen under RPCS3 (2026-11-26); on a
console not yet.

## The screen

The screen is the console's video mode, except that a console set to
1080 lines is asked for 720 where the display takes them (`open`,
`videoGetResolutionAvailability`). Measured on a console (2026-12-21,
Kerwan's city at 1440 by 1080 in a 1920 by 1080 mode): the RSX ended a
frame some 13 ms after the layer had handed over its last command, so
about one flip in five was not shown at its vertical blank and the
frame after it waited up to a whole blank for it (`present`), while
both of the processor's threads had their frame done in 15 ms. The
RSX's time is the pixels it fills (the measurements below), and 720
lines are 44% of 1080's.

## Tiled surfaces

What the RSX draws into is a tiled region of its memory: rows of one of
the RSX's own pitches (`gcmGetTiledPitchSize`), from a multiple of 64 KB
and 64 KB whole, bound with `gcmSetTileInfo` and `gcmBindTile` (no
compression). A region holds its surface's rows rounded up to 64: the
RSX reaches past the last row of a surface whose height is no multiple
of that. Three screen buffers of 1080 rows exactly, placed against each
other, showed stray blocks at the bottom right of one and the top left
of the next, over the bars beside the picture too. The screen's buffers are laid out so, and so is a
renderbuffer and a texture given no texels, which is a framebuffer's;
a surface's region is bound when the surface is set, and the RSX's 15
regions go to the surfaces last drawn into. The bytes are where they
would be without a region, so a surface is read back and sampled as any
other image.

Measured on a console (2026-11-27, 20 layers of 1440 by 1080 with a
fragment program of three instructions): a blended, depth-tested pixel
takes 3.07 ms a million in memory the RSX was told nothing of and 1.03
in a region; a plain one 0.94 and 0.60. With the layer's long fragment
programs the program is the limit either way (2.27 and 2.25), which is
why the regions alone change little in the game. The game's pictures on
the console are the same byte for byte with and without them.

## The RSX's vertex cache

The RSX keeps the vertices it has read by where they are. The layer
tells it to forget them (`rsxInvalidateVertexCache`, `tell_vertices`)
before the first draw after vertices were written into its memory: a
buffer written again where it was, or a block given back and taken
again, has other vertices at an address the RSX has read before, and
it drew with the old ones. The picture's copy to the screen came out
askew for a frame so, one of its two triangles the copy's before it
(a copy's six vertices are a block of their own each time, and the
layer's allocator gives a block back out at once). The command is
written between draws only: a draw whose commands are being laid out
(an instance's colours written on the way) marks the vertices as
written and the next draw tells the RSX. Written among a draw's own
words, it froze a level's first picture.

## The RSX's texture cache

The texels are kept the same way, and told to go the same way
(`rsxInvalidateTextureCache`, `tell_texels`): before the first draw
after texels changed, whether the processor wrote them (an image or a
part of one, a chain, a new texture's memory) or the RSX drew or copied
them (a surface the next draws read as a texture). Without it the
console drew stale pieces of old texels: the static of the pause menu's
panels in short strokes over their letters and the vendor's icons.
RPCS3 keeps no texture cache, so it never showed there.

## What the RSX was last told

A picture's effect and 2D draws come by the hundred and differ from one
to the next in a texture or a blend. The layer keeps what it last told
the RSX, and a draw tells it what differs (`rsxgl_draw.cpp`, "What the
RSX was last told"):

- an attribute's vertex array, by where it is and its form;
- a unit's texture, by its memory, shape and sampling;
- the constants of the direct, effect and sky programs, row by row, and
  the GL program they were worked out from: a draw of that program with
  no uniform changed since (`Program::changed`, counted where a
  uniform's value is set to another) works nothing out;
- the blend apart from the rest of GL's state, and neither when a
  setter is given the value GL has.

Only words the layer writes a command at a time are followed. A
record's words copied into the buffer, an instance's written in place
and a pass's by the SPU forget what they may have changed
(`forget_told`), a load of another vertex program ends the constants,
and while a record is being taken (`Capture`) nothing is compared or
kept. A new way of writing words has to forget too: a draw that tells
nothing after words the layer did not follow draws with the state those
words left (on the docks: dull explosions, a flame missing).

## Batches of one vertex array

`glDrawArrayBatchesOPENRAC` (`gl.h`) is many draws of the bound vertex
array with the bound effect program in one call: each batch
(`DrawBatchOPENRAC`) has its vertices, a texture and how it is sampled,
a blend, the values of five of the program's uniforms, and about how
many of the framebuffer's pixels its triangles cover (`pixels`, 0 when
not known). The effect renderer's quads come so (`draw_array_batches`,
whose batches `draw_batch_run` draws).

The first batch is a draw like any other (`begin_draw`). Each one after
it is compared with the batch before it, where the two lie and as whole
numbers, and only what differs is set; when a uniform changed, the six
rows of the direct program's constants and the fragment program are
those of the set of values, worked out once a call and kept (eight sets,
the oldest replaced), and `load_program` sends the rows of them the RSX
has not already. The texture goes through `load_texture` with the
batch's sampling, so the textures' own parameters are not read.

A value made up again in order to be compared (a uniform's four numbers,
a packed colour) is written to memory and read straight back, which the
PPE waits for: that was 1 us a batch before the batches were compared in
place.

## Fragment programs by their parts

The RSX fills a pixel the faster the shorter its fragment program. On a
console (2026-11-27, 20 layers of 1440 by 1080) a pixel of `direct.fp`
whole, 36 instructions, takes 2.27 ms a million whatever the draw asks
of it, and one of a program of three or of seven instructions 0.94 (0.60
in a tiled region).

`mesh.fp` and `direct.fp` do everything their GLSL does and weigh by
nothing what a draw does not ask for. Each has parts a draw can do
without: a line ending in `#@` and a name is of that part
(`mesh.fp`: material, cutout, leftout, fog, added; `direct.fp`: fog,
alphatest, weight). The build assembles a program for every set of parts
(`programs/variant.cmake`, 32 of `mesh.fp`, 8 of `direct.fp`, 4 of
`modulate.fp`, whose parts are weight and seen), and a
draw takes the one with the parts its numbers need (`mesh_parts` and
`direct_parts` in `rsxgl_draw.cpp`). The vertex programs are the same
for every set, so a draw's fragment program is told to the RSX apart
from its vertex program. A copy between framebuffers has `copy.fp`,
three instructions.

An effect draw (`effect.vp`) whose texture function is MODULATE with the
texture's alpha, without fog or an alpha test, has `modulate.fp`: seven
instructions for `direct.fp`'s nineteen, ten for its twenty-three with
the part `weight` (the source weighed by its alpha, an additive blend).
`effect_fragment` in `rsxgl_draw.cpp` takes it where the draw's numbers
fit and makes `texcoord[1]` what it reads there; the vertex program and
its other constants are `direct.fp`'s. It leaves out the division by q
(`effect.vp`'s q is 1) and the terms the numbers weigh by nothing, and
cuts alpha off at 1 once where `direct.fp`'s is cut off again as it is
written, so a pixel can differ by one level of one channel. The quads of
an explosion are such draws, and cover the picture five to twenty times
over: on a console (2027-01-02) the RSX takes 0.75 ms a million of their
pixels with it and 1.26 with `direct.fp`, depth tested and blended.

Under RPCS3 the layer's checks pass and Veldin's pictures are the same
byte for byte as with the whole programs, but for the frames that fall
on another moment of a run. On a console the game has not been measured
with them yet.

## The effects' quads at a smaller size

A burst close to the camera is 5 to 17 million pixels of the effect
renderer's quads in a frame, seven to twenty-five times the picture,
and `modulate.fp` still takes the RSX 0.75 ms a million of them. A run
of batches that covers the target three times over or more
(`kSmallerFrom`, by the batches' `pixels`, which the effect renderer
works out from each quad's corners) is drawn into a target of half the
width and half the height, a quarter of the pixels, and that is laid
over the target once (`draw_array_batches` in `rsxgl_draw.cpp`). The
batches before and after the run are drawn as they were, and so is a
call without such a run.

A batch may be of a run when it is one of `modulate.fp`'s draws,
blended source-over by its alpha or added by it (`may_be_smaller`), in
a call that draws to the whole of a target with a depth buffer, depth
tested and not written, without a scissor (`smaller_call`).

The smaller target is the layer's own (`own_framebuffer`), colour
alone. The depth test is the fragment program's: `modulate.fp`'s part
`seen` samples the target's depth buffer on unit 1 where the pixel is
(`effect.vp`'s `texcoord[7]`), the unit compares what it samples with
the pixel's depth (`GCM_TEXTURE_ZFUNC_LEQUAL` is GL_GEQUAL's test here;
the sample's x is 1 where the pixel is seen and 0 where it is hidden),
and alpha is multiplied by that. The unit samples linearly: a pixel of
the smaller target has its middle between four of the depth buffer's,
the RSX weighs the four comparisons, and an edge in front of a burst is
as soft as one pixel. Sampled nearest it has steps of two pixels.

The smaller target starts as nothing, colour and alpha 0. Colour blends
there as it would in the target. Alpha gathers what the batches hide of
the picture under them: its factors are ONE, ONE_MINUS_SRC_ALPHA for a
source-over batch and ZERO, ONE for an added one, which hides nothing.
So the whole is laid over the target with one ONE, ONE_MINUS_SRC_ALPHA
blend, sampled linearly (`draw_copy`).

What differs from the batches drawn as they were:

- the edges, as above;
- smoke in many thin layers by 1 to 4 levels, gathered in 8 bits a
  channel once more than in the target;
- the target's alpha. Each batch would have written its own there, and
  laying the smaller target over writes colour alone. A blend that reads
  the target's alpha therefore keeps what is before it as it was: in a
  call, no batch before the last one of such a blend is of a run; and
  when a draw of such a blend comes after a run worth drawing smaller,
  the next frame's runs are drawn at the target's size, for as long as
  one does (`State::alpha_read`, noted by `apply_state`).

On a console (2027-01-03) the docks' three windows of bursts hold 59.0
to 59.7 pictures a second on the console's own clock with it and 55.9 to
57.8 without, and a third to over half of the effects' calls in a
fight have such a run (`docs/port/PS3.md`, "The effects' quads at a
smaller size").

## Z-cull

The RSX runs the fragment program for a pixel the depth test then
throws away: behind what is drawn a pixel costs what a seen one does.
Z-cull is its coarse depth test ahead of the program, kept in a cull
memory of 0x300000 pixels that up to eight depth buffers share
(`gcmBindZcull`, `claim_cull` in `rsxgl_objects.cpp`).

A depth buffer takes cull memory when the whole of it is cleared and
keeps it while it is cleared frame after frame. Two buffers of 1440 by
1080 do not both fit: the screen's gives way to an image's, since scenes
are drawn into images. The cull is for the game's order of depths, the
nearest the greatest (`GCM_ZCULL_GREATER`); a draw that writes depths
under another comparison, or a clear within a scissor, sets it aside for
that buffer until its next whole clear.

Measured on a console (2026-11-28, 20 layers of 1440 by 1080, the
direct program whole): a pixel behind a layer drawn takes 2.24 ms a
million without z-cull and 0.16 with it; behind a cleared depth 0.06.
Veldin's opening, the layer's time a frame with and without: about 15
against 27 ms where Ratchet walks, 36 against 44 and 54 against 67 in
the ship's fire. Eight of nine shots of the two runs are the same byte
for byte; the ninth falls on another moment of the fire.

A binding made anew culls nothing until the buffer is cleared
(`rsxSetZCullInvalidate`, then the clear), so a buffer is bound once and
not from surface to surface. The cull's direction LESS culled nothing
under the game's comparison; its formats MSB and LONES did the same.

## Which way up

A texture's and an off-screen framebuffer's rows are in GL's order in
memory, the first row y = 0, so what is drawn into a texture is sampled as
GL samples it and no texture coordinate is turned. The screen's rows run
downwards. The RSX's window coordinates count rows of memory, so the
viewport and the scissor turn y over on the screen and nowhere else, and
with them the winding that faces front.

## Waiting for the RSX

The RSX runs behind the program: a draw is queued and reads its vertices
and textures later. `present` hands over the frame's commands, queues its
flip once the flip before it has been shown, and makes the next of three
colour buffers the one drawn into. A flip is shown at the vertical blank
(`GCM_FLIP_VSYNC`), so the screen never holds parts of two pictures. The
RSX waits for no flip: the screen shows the last picture or the one before
it, and the frame being drawn has the third buffer. Memory GL gave up during the frame
(`glDeleteTextures`, a buffer's old store, a copy's vertices) is given
back to the RSX's allocator then, when nothing queued reads it. A wait
that lasts five seconds says so once in the log, with where the RSX is
reading its commands: a queue it has stopped reading is otherwise a
program that hangs in silence.

Every 120 frames the verbose log has a line of what the layer did
(`rsxgl: 120 frames: 904 draws (0 written in place, 0 of them by the SPU and 0 of those again) of 904 asked for, 0 left out, 120 copies`): draws left out
are draws of a program the layer has no RSX program for, and no draws at
all is a renderer that was given nothing to draw.

## The command buffer's pieces and the SPU

librsx writes commands up to the context's end and calls the context's
callback from inside the command that no longer fits. The system's own
callback hands the RSX what is written and goes on in the next 32 KB,
some forty times a frame. The layer's callback (`next_piece`, called
through a descriptor of two 32-bit words the layer makes itself) gives
one piece to the buffer's end, or to where the RSX still reads, and goes
around the buffer's end with a jump. Along a frame `hand_over_written`
hands the RSX what is written every 32 KB.

An SPU writes the commands of ties' and shrubs' instances
(`rsxgl_spu.h`, `spu/instances.c`; `OPENRAC_RSX_SPU=0` leaves them to the
layer): the layer leaves their room in the piece, queues the draw as a
job and goes on. The RSX is handed the commands before the first job not
yet done; the layer waits for the queue (`join_instances`) before a
frame's end and before it changes what a job reads. The SPU's sums are singles cut short where the vector unit
rounds: its constants differ from the layer's in their last bits, so
every draw of an instance goes the same way.

## A pass by the SPU

A pass of the ties or of the shrubs (their solid materials, their
cutouts, the cutouts' translucent texels) is one job of the SPU's
(`rsxgl_draw.cpp`, "Passes written by the SPU"; `spu/instances.c`,
`pass`; `OPENRAC_RSX_PASSES=0` leaves the pass to the layer, a replay
for each group and a job for each draw). The renderer names a layer's
groups once (`glPassTableOPENRAC`) and hands a pass over with the bytes
of a visibility test it has asked for and not waited for
(`glReplayPassOPENRAC`). The layer keeps, for each pass, every group's
words as the SPU reads them: what unbinds the attributes the group does
not bind, the record's binds, and for each draw the record's state, its
texture and the draw's own words. The SPU reads the test's bytes, and
for each group with an instance seen writes those words and the
instances seen, one after the other, into a ring of words outside the
command buffer; the layer left a line of four words of nothing in the
buffer, into which the SPU writes the call of the pass's words, and the
RSX is handed that line when the job is done. The layer counts no bytes
and leaves no room.

What holds a table together:

- **Records.** A pass is handed over when every group of the table has a
  record that holds; until then the renderer draws it group by group, and
  has up to 16 groups without a record drawn into theirs each frame, seen
  or not (`glPassMissingOPENRAC`). A record of no draw (a group without a
  primitive of the pass) holds for good. A group's records are at its
  place among the pass's, which the table names: a scenery group's is its
  key's number in the level, so a regroup moves no record, and the
  renderer drops the records of the groups it made again alone.
- **Validity.** A buffer or a vertex array a table reads has the tables
  made again when it changes (`pass_sources_changed`), and such a buffer
  is never written in place: nothing is looked at group by group when a
  pass is handed over. Making a table again keeps each record whose own
  buffers and vertex array are as they were: a group's instances given
  again (scenery come into or gone out of its distance) end no record;
  a buffer or vertex array deleted ends them all (`records_ended`).
- **Textures.** A draw's texture is where it is now: its words in the
  table are written again when the texture has other memory, as the
  game's animated textures have every frame.
- **Colours.** An instance whose light stream is not in its bucket is
  written without colours and noted in a list; the layer makes the
  stream and binds it in the ring's words before the RSX is handed the
  call.
- **The ring.** 2 MB of the memory the RSX reads commands from, after
  the command buffer (`side_words`), less its last 64 KB. A frame's
  passes follow the last frame's; the ring's room is what the frames the
  RSX has not drawn to their end have not taken. The words go around the
  ring's end by a jump, inside the called words.

Found on a console and not under RPCS3 (2026-12-22):

- Nothing clears the SPU program's memory before it starts: a variable
  that has to begin at zero is set in `main`.
- The RSX reads its commands ahead. With a pass's small draws in the
  last hundreds of bytes of the memory it may read, the console froze
  whole, without a word in the log; other frames of the same passes
  were drawn. The ring ends short of that memory's end.
- The RSX's place among its commands (`gcmControlRegister::get`) is
  outside the command buffer while it runs called words: the buffer's
  pieces are laid out from the last place seen inside (`next_piece`).
- A call and its return, a jump out of the buffer and back, and a jump
  inside called words are all carried out, 300 calls a frame and across
  flips.

Measured on a console (2026-12-22, Kerwan's benchmark at 960 by 720,
its first 7,400 frames): the render thread's job 8.7 ms a frame with
the passes and 9.7 without; in a recording of 40 s the ties 0.43 ms a
frame against 1.79, the shrubs 0.26 against 0.41. The SPU works 1.3 to
2.4 ms of a frame.

## Against the desktop's picture

The port's own OpenGL renderer, built for x86 and run under Mesa's
software rasteriser with the console run's arguments, writes the same
frames (`OPENRAC_SHOT`), and the two are compared pixel for pixel. On
Veldin (2026-11-25), frames of the opening without effects in view differ
in 0.2% of their pixels by more than 16 of 255 in a channel. Smoke and
fire are drawn since; their frames have not been measured again (the
reference is of the tree before the last merge of `master`).
Also missing: the shadows and the haze, whose programs the layer has not.

## On a console

The layer's test passes on a console (a CECHA, 2026-11-25) and the game
draws there what it draws under RPCS3. What the console asks that the
emulator does not:

- **RSX memory is read and written in its own alignment.** A load of
  it wider than its address's alignment stops the program: an 8-byte
  load at an address that is a multiple of 4 and not of 8, which GCC
  makes of a 16-byte `memcpy` and may make of two neighbouring fields.
  Loads of a word at a word's place and of bytes are fine. So nothing in the
  layer takes a pointer into RSX memory and reads or writes through
  it: `read_memory`, `write_memory`, `fill_memory`, `read_word` and
  `write_word` (`rsxgl_internal.h`) move a word at a time where the
  RSX's side is a word's place and a byte at a time before and after,
  through volatile pointers, which the compiler does not join.
- A program that does not end by itself is ended from outside only by
  restarting the console: the layer does not yet hear the XMB's
  request to quit.

## Under RPCS3

What the emulator needs of the layer, none of it wrong on the console:

- `Shader Mode: Shader Recompiler`. With the asynchronous one a draw is
  left out while its pipeline is compiled, and a check that draws once
  reads the picture without it.
- The first draw into a framebuffer that has never been drawn into is
  lost; the same draw after it is not. Seen in the layer's test, not
  explained.
- A read-back needs a real renderer and `Write Color Buffers: true`, as
  the probe's ([tools/ps3/rsx-probe](../../tools/ps3/rsx-probe/README.md)).
  RPCS3 writes a surface back to the program's memory when it stops
  being the target, so `glReadPixels` points the RSX at the screen's
  other colour buffer before it reads.
- Onto an X8R8G8B8 surface it blended with a source alpha of one. The
  screen's surface is A8R8G8B8 (its alpha is never shown); the console
  itself was not asked.
