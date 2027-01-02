# Compatibility options

The `scene.compatibility.*` properties keep the look of old scenes. All of them
are off by default. Set them before the meshes are defined.

These options bring back old bugs, not old features. They all work in the same way:
`false` renders with the fix, `true` renders with the old bug, as in the earlier
versions. Use them only to render old scenes. They are deprecated and will be
removed in a future version of LuxCore.

## scene.compatibility.legacynegativescale

Default: `false`.

An object with a negative scale (for example a mirrored object) keeps its front
side: its normals are transformed together with the object. LuxCore v2.4 - v2.11
flipped the normals of these objects instead. This is visible with glass, volumes,
two-sided materials and light emitting materials.

Set the property to `true` to render an old scene as in LuxCore v2.4 - v2.11, on
CPU and GPU.

The option is for the whole scene. To add a new mirrored object to an old scene,
apply the scale in the 3D software first (Blender: Ctrl+A > Scale) and check the
normals. The object has no negative scale any more, and it renders in the same way
with the option on or off.

## scene.compatibility.legacyglossycoating

Default: `false`.

In LuxCore v2.4 - v2.11 the Glossy Coating material was too dark on the GPU: a
part of the light was lost. The CPU was right.

Set the property to `true` to render an old scene on the GPU as in LuxCore
v2.4 - v2.11. The CPU engines ignore it.

## scene.compatibility.legacyshadowtransparency

Default: `false`.

In LuxCore v2.4 - v2.11 the light behind a material with `transparency.shadow` was
wrong in the path tracing engines (PATHCPU, PATHOCL and the tile and real time
versions):

- some light was added twice, and the second time without the absorption of the
  volumes. For example, the reflection of a lamp behind coloured glass or liquid
  was too bright;
- on the GPU, a part of the light was lost in other cases, for example with light
  tracing (`path.hybridbackforward.enable`).

Set the property to `true` to render an old scene as in LuxCore v2.4 - v2.11, on
CPU and GPU. Set it before the rendering starts.
