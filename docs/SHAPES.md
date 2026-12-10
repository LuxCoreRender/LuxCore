# Shapes, submeshes and shape modifiers

## Overview

A **Shape** (`luxrays::Shape`, `include/luxrays/core/shape.h`) is a handle that
groups the submeshes of one object. It owns the shape name and the **canonical
(shared) vertex buffer**; each submesh is an `ExtTriangleMesh` that references
that buffer.

A **submesh** is one `ExtTriangleMesh` of the group. Submeshes of a shape
share the canonical point buffer, so shared edges stay welded (watertight)
across material slots / islands.

**Why decouple Shape and mesh at all?** To handle **discontinuities in mesh
varying data** (normals, UVs, colors, alphas, AOVs). Positions and topology
are continuous across a UV seam or a hard edge, but the varying data is not:
two faces meeting at a split normal need different normals at the same point.
Keeping one canonical position buffer per Shape (welded points) and letting
each submesh store its own compacted varying arrays — indexed into the buffer
through its vertex map — represents those discontinuities exactly, without
duplicating points. Displacing the canonical buffer (displacement modifier,
object transform) then moves every submesh consistently, so the surface stays
watertight; and shape-level modifiers can run once on the shared buffer while
mesh-level ones run per submesh, preserving the discontinuous attributes.

A mesh **always** stores only the vertices its triangles actually reference —
it is never allowed to own its points directly: the triangle indices are
**local** (`0..countVertices-1`) and a **vertex map** (`vertexMap[local] =
global`) maps them into the Shape's canonical buffer. All per-vertex data
(positions, normals, UVs, colors, alphas, vertex AOVs) is compacted through the
map at construction (`ExtTriangleMesh::CompactVertexData`, always run, even
when the map turns out to be the identity); triangle topology and triangle AOVs
are not touched. `Scene::RegisterMeshShape` enforces the invariant at
registration: the mesh must have a vertex map and every mapped index must be in
range of the Shape's buffer. `MakeGlobalView()` rebuilds a transient
global-indexed view of a submesh for shape-level work (the view carries an
identity vertex map over the canonical buffer, so sibling views can be merged
index-by-index); `MakeCompactView()` rebuilds a submesh compacted on a given
map (used to rebase a modifier result onto the result Shape's buffer).

## Shape modifiers

**Shape modifiers** (`src/slg/shape_modifiers/`, base class
`slg::ShapeModifier`) transform a whole Shape — e.g. subdivision
(`subdiv.h`), tessellation (`tessellate*.h`), displacement
(`displacement.h`), merge-on-distance, simplify, pointiness, AOV shapes...
`Scene::ParseShapes` distinguishes **data-importing shapes** (which build a
Shape directly from external data and need no source Shape) from **shape
modifiers** (which take one or several source Shapes). The modifiers are
further split into three sub-categories, each with a distinct API
(`CreateShapeModifier`, a free parser helper, not a Scene method):

| Sub-category | API | Sources | Result | Examples |
| --- | --- | --- | --- | --- |
| **Vertex-level** | static `XShape::ApplyToShape(srcShape, …)`, run **once** on the whole source Shape | one Shape | one Shape | `displacement`, `mergeondistance`, `tessellate`, `subdiv` (uniform *and* adaptive: one `ApplyToShape` entry point, `maxedgescreensize > 0` switches to the camera-driven adaptive loop), `simplify` (per-submesh engines in parallel, but ONE global error threshold E taken from the merged candidate pool of all submeshes; `target` is a global triangle budget) |
| **Group** | `GroupShape` built once and `Refine`d once | several Shapes (multi-source) | one Shape | `group` |
| **Mesh-level** | per-submesh `createModifier(&submesh)` + `Refine()`, results grouped | one Shape | one Shape (or one per source submesh) | `pointiness`, `subdiv_old`, `harlequin`, `simplify_old`, `islandaov`, `randomtriangleaov`, `edgedetectoraov`, `bevel`, `cameraprojuv` |

Data-importing shapes (`mesh`, `inlinedmesh`, `strands`) are handled by the
free helper `ParseDataImportingShape` (not a Scene method) and are **not**
modifiers: they need no source Shape and produce a single result submesh named
after the shape.

**Why per-submesh for mesh-level modifiers?** The per-submesh path exists to
preserve **discontinuities** (see below): mesh-level modifiers operate on each
submesh separately, so normals/UVs/colors/AOVs stay consistent within a
submesh and are never blended across a discontinuity. The vertex-level path is
the exception: it operates on the shared canonical buffer once and is only
well-defined where the surface is continuous.

## Rationale: discontinuity handling

Shape-modifying operations are only well-defined where the surface is
continuous. UV seams, hard edges, material boundaries and creases are
**discontinuities**: across them, vertex data (normals, UVs, colors, AOVs) must
not be interpolated or merged. That is why the exporter splits a mesh into
submeshes at discontinuities (varying-data islands) instead of exporting one
big mesh, and why mesh-level modifiers operate **per submesh**: the modifier is
built once per submesh and `Refine`d independently, so discontinuous attributes
(normals, UVs, colors, AOVs) stay consistent within a submesh and are never
blended across a seam. Vertex-level modifiers are the exception: they operate
on the shared canonical buffer once (via `ApplyToShape`) and are only
well-defined where the surface is continuous.

Islands that share **no vertex** have no discontinuity between them, so the
exporter packs them into a single submesh (per material slot) to keep the
submesh count low on fragment-heavy models (foliage cards, roof tiles); only
islands sharing a vertex stay in separate submeshes. Islands sharing a vertex
always differ in varying data on the shared edge, so packing those would
blend attributes across the seam — the exporter never does that.

**Simplify and seams:** the points shared by several submeshes (cardinality
>= 2 over the canonical buffer, i.e. the island seams above) are *frozen*:
never removed and never moved. An edge removing a frozen point is rejected;
an edge collapsing INTO one is allowed, with the collapse point forced to the
frozen point's exact position, so seams stay welded. For the same reason,
`preserveborder` protects the *real* shape borders only (edges used once across
all the submeshes of the shape — a hole), not the per-submesh island borders.
