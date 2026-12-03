/***************************************************************************
 * Copyright 1998-2026 by authors (see AUTHORS.txt)                        *
 *                                                                         *
 *   This file is part of LuxCoreRender.                                   *
 *                                                                         *
 * Licensed under the Apache License, Version 2.0 (the "License");         *
 * you may not use this file except in compliance with the License.        *
 * You may obtain a copy of the License at                                 *
 *                                                                         *
 *     http://www.apache.org/licenses/LICENSE-2.0                          *
 *                                                                         *
 * Unless required by applicable law or agreed to in writing, software     *
 * distributed under the License is distributed on an "AS IS" BASIS,       *
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*
 * See the License for the specific language governing permissions and     *
 * limitations under the License.                                          *
 ***************************************************************************/

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <boost/format.hpp>

#include <functional>
#include <unordered_set>

#include "luxrays/core/exttrianglemesh.h"
#include "luxrays/core/shape.h"
#include "luxrays/usings.h"
#include "luxrays/utils/cyhair/cyHairFile.h"
#include "slg/scene/scene.h"
#include "slg/utils/filenameresolver.h"

#include "slg/shape_modifiers/meshshape.h"
#include "slg/shape_modifiers/pointiness.h"
#include "slg/shape_modifiers/strands.h"
#include "slg/shape_modifiers/groupshape.h"
#include "slg/shape_modifiers/subdiv.h"
#include "slg/shape_modifiers/subdiv_old.h"
#include "slg/shape_modifiers/tessellate.h"
#include "slg/shape_modifiers/displacement.h"
#include "slg/shape_modifiers/harlequinshape.h"
#include "slg/shape_modifiers/simplify_old.h"
#include "slg/shape_modifiers/islandaovshape.h"

// Include experimental SimplifyShape2 if enabled
#include "slg/shape_modifiers/simplify.h"
#include "slg/shape_modifiers/randomtriangleaovshape.h"
#include "slg/shape_modifiers/edgedetectoraov.h"
#include "slg/shape_modifiers/bevelshape.h"
#include "slg/shape_modifiers/cameraprojuv.h"
#include "slg/shape_modifiers/merge_on_distance.h"

using namespace luxrays;
using namespace slg;

namespace slg {

// === Shape modifier source-resolution helper ===
//
// Resolves the source Shape of a shape modifier. A shape modifier takes one or
// several source Shapes; a source name may also be a mesh name (e.g. old scene
// files): it is resolved through the mesh's shape name. Holds the ParseShapes
// block state (blockShapes / blockIndex, the latter only containing already
// created shapes) and the captured Scene. Declared a friend of Scene (see
// scene.h) so its methods can access Scene's private internals (GetTexture,
// GetShapes, GetExtMeshes, IsShapeDefined, IsMeshDefined).
struct ShapeModifierSourceResolver {
	Scene &scene;
	const std::vector<ShapeUPtr> *blockShapes;
	const std::unordered_map<std::string, std::size_t> *blockIndex;

	std::string ResolveSourceShapeName(const std::string &name) const {
		if (scene.IsShapeDefined(name))
			return name;
		if (scene.IsMeshDefined(name)) {
			const auto &mesh = scene.GetExtMeshes().GetExtMesh(name);
			const std::string &meshShapeName =
				mesh.GetShapeName().empty() ? name : mesh.GetShapeName();
			if (scene.IsShapeDefined(meshShapeName))
				return meshShapeName;
		}
		return name;
	};

	bool IsSourceShapeDefined(const std::string &name) const {
		if (blockIndex) {
			const auto it = blockIndex->find(name);
			if (it != blockIndex->end())
				return (*blockShapes)[it->second] != nullptr;
		}
		return scene.IsShapeDefined(ResolveSourceShapeName(name));
	};

	const Shape &GetSourceShape(const std::string &name) const {
		if (blockIndex) {
			const auto it = blockIndex->find(name);
			if (it != blockIndex->end() && (*blockShapes)[it->second])
				return *(*blockShapes)[it->second];
		}
		return scene.GetShapes().GetShape(ResolveSourceShapeName(name));
	};
};

// === Vertex-level modifiers (ApplyToShape) ===
//
// Vertex-level modifiers (displacement, merge on distance, tessellate, subdiv
// uniform) are applied ONCE on the source Shape, on its common point buffer:
// all the result submeshes share the same displaced/welded buffer, so shared
// edges stay welded (watertight). They are implemented as static
// XShape::ApplyToShape and return a Shape directly.
luxrays::ShapeUPtr ApplyVertexModifiers(
	Scene &scene,
	const Properties &props,
	const std::string &shapeName,
	const std::string &shapeType,
	const std::string &propName,
	ShapeModifierSourceResolver &resolver
) {
	// displacement
	if (shapeType == "displacement") {
		const std::string sourceName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!resolver.IsSourceShapeDefined(sourceName))
			throw std::runtime_error("Unknown shape name in a displacement shape: " + shapeName);

		TextureConstRef tex = scene.GetTexture(props.Get(Property(propName + ".map")(0.f)));

		DisplacementShape::Params params;

		const std::string vectorSpaceStr =
			props.Get(Property(propName + ".map.type")("height")).Get<std::string>();
		if (vectorSpaceStr == "height")
			params.mapType = DisplacementShape::HIGHT_DISPLACEMENT;
		else if (vectorSpaceStr == "vector")
			params.mapType = DisplacementShape::VECTOR_DISPLACEMENT;
		else
			throw std::runtime_error("Unknown map type in displacement shape: " + shapeName);

		// Blender standard: R is an offset along
		// the tangent, G along the normal and B along the bitangent.
		// So map.channels = 2 0 1
		//
		// Mudbox standard: map.channels = 0 2 1
		const Property defaultPropChannels = Property(propName + ".map.channels")(2u, 0u, 1u);
		const Property propChannels = props.Get(defaultPropChannels);
		if (propChannels.GetSize() != 3)
			throw std::runtime_error("Wrong number of map channel indices in a displacement shape: " + shapeName);
		params.mapChannels[0] = Min(propChannels.Get<u_int>(0), 2u);
		params.mapChannels[1] = Min(propChannels.Get<u_int>(1), 2u);
		params.mapChannels[2] = Min(propChannels.Get<u_int>(2), 2u);

		params.scale = props.Get(Property(propName + ".scale")(1.f)).Get<double>();
		params.offset = props.Get(Property(propName + ".offset")(0.f)).Get<double>();
		params.uvIndex = Clamp(props.Get(Property(propName + ".uvindex")(0)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);
		params.normalSmooth = props.Get(Property(propName + ".normalsmooth")(true)).Get<bool>();

		return DisplacementShape::ApplyToShape(
			resolver.GetSourceShape(sourceName),
			tex,
			params,
			shapeName
		);
	}

	// merge on distance
	if (shapeType == "mergeondistance") {
		const std::string sourceName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!resolver.IsSourceShapeDefined(sourceName))
			throw std::runtime_error(
				"Unknown source shape name '" + sourceName + "'"
				+ "in mergeondistance shape '" + shapeName + "'"
			);

		const u_int tolerance = Clamp(
			props.Get(Property(propName + ".tolerance")(1)).Get<u_int>(),
			1u,
			std::numeric_limits<u_int>::max()
		);

		bool importNormals = props.Get(Property(propName + ".importnormals")(false)).Get<bool>();

		return MergeOnDistanceShape::ApplyToShape(
			resolver.GetSourceShape(sourceName),
			tolerance,
			importNormals,
			shapeName
		);
	}

	// tessellate
	if (shapeType == "tessellate") {
		const std::string sourceName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!resolver.IsSourceShapeDefined(sourceName))
			throw std::runtime_error("Unknown shape name in a tessellate shape: " + shapeName);

		// rate is an exponent: each edge is split into N = 2^rate segments
		// (default rate = 2, i.e. N = 4)
		const u_int rate = props.Get(Property(propName + ".rate")(2)).Get<u_int>();
		const bool interpolatedNormals = props.Get(
			Property(propName + ".interpolatednormals")(true)
		).Get<bool>();

		// Tessellate the whole source shape as one merged mesh when its
		// submeshes share the point buffer (watertight), resplit per submesh
		return TessellateShape::ApplyToShape(
			resolver.GetSourceShape(sourceName),
			rate,
			interpolatedNormals,
			shapeName
		);
	}

	// simplify (shape-level: each submesh simplified separately, in
	// parallel, preserving the points shared by several submeshes)
	if (shapeType == "simplify") {
		const std::string sourceName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!resolver.IsSourceShapeDefined(sourceName))
			throw std::runtime_error("Unknown shape name in a simplify shape: " + shapeName);

		const float target = props.Get(Property(propName + ".target")(.25f)).Get<double>();
		const float edgeScreenSize = Clamp(
			props.Get(Property(propName + ".edgescreensize")(0.0)).Get<double>(),
			0.0,
			1.0
		);
		const bool preserveBorder = props.Get(Property(propName + ".preserveborder")(false)).Get<bool>();

		return SimplifyShape2::ApplyToShape(
			resolver.GetSourceShape(sourceName),
			CameraConstPtr(&scene.GetCamera()),
			target,
			edgeScreenSize,
			preserveBorder,
			shapeName
		);
	}

	// subdiv (uniform path: Shape-level subdivision, i.e. no maxedgescreensize)
	if (shapeType == "subdiv") {
		const std::string sourceName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		const u_int maxLevel = props.Get(Property(propName + ".maxlevel")(2)).Get<u_int>();
		const float maxEdgeScreenSize = Max(
			props.Get(Property(propName + ".maxedgescreensize")(0.0)).Get<double>(),
			0.0
		);

		if (maxEdgeScreenSize > 0.f)
			return nullptr;  // adaptive path: handled per-submesh by ApplyMeshModifiers

		if (!resolver.IsSourceShapeDefined(sourceName))
			throw std::runtime_error("Unknown shape name in a subdiv shape: " + shapeName);

		const float sharpnessThresholdRadians = props.Get(
			Property(propName + ".sharpnessthreshold")(0.512)).Get<double>();
		const float creaseWeight = props.Get(
			Property(propName + ".creaseweight")(10.0)).Get<double>();

		const std::string creasesProp = props.Get(
			Property(propName + ".creases")("computed")).Get<std::string>();
		SubdivCreaseMode creaseMode;
		if (creasesProp == "none")
			creaseMode = SubdivCreaseMode::NONE;
		else if (creasesProp == "imported")
			creaseMode = SubdivCreaseMode::IMPORTED;
		else if (creasesProp == "computed")
			creaseMode = SubdivCreaseMode::COMPUTED;
		else
			throw std::runtime_error("Unknown creases mode in a subdiv shape: " + creasesProp);

		const int matSlot = props.Get(Property(propName + ".matslot")(-1)).Get<int>();

		return SubdivShape::ApplyToShape(
			resolver.GetSourceShape(sourceName),
			maxLevel,
			sharpnessThresholdRadians,
			creaseWeight,
			creaseMode,
			matSlot,
			shapeName
		);
	}

	return nullptr;  // not a vertex-level modifier
}

// === Group modifier (multi-source) ===
//
// A group aggregates the submeshes of several source shapes into a single
// merged result submesh (named after the group). Its members are listed
// inline (not through a single .source). It is built once and refined once.
luxrays::ShapeUPtr ApplyGroupModifier(
	Scene &scene,
	const Properties &props,
	const std::string &shapeName,
	const std::string &propName,
	ShapeModifierSourceResolver &resolver
) {
	std::vector<GroupShape::MeshRefWrapper> meshes;
	std::vector<Transform> trans;
	for (auto const &shapeNamesKey : props.GetAllUniqueSubNames(propName, true)) {
		// Extract the index
		const auto shapeNamesNumberStr = Property::ExtractField(shapeNamesKey, 3);
		if (shapeNamesNumberStr == "")
			throw std::runtime_error(
				"Syntax error in group shape definition: " + shapeName
			);

		const auto prefix = propName + "." + shapeNamesNumberStr;

		const auto name = props.Get(
			Property(prefix + ".shape")("shape")
		).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(name))
			throw std::runtime_error(
				"Unknown shape name in a group shape " + shapeName + ": " + name
			);

		for (auto &sub : resolver.GetSourceShape(name).GetSubmeshes())
			meshes.emplace_back(sub.get());

		if (props.IsDefined(prefix + ".transformation")) {
			const Matrix4x4 mat = props.Get(
				Property(prefix + ".transformation")(Matrix4x4::MAT_IDENTITY)
			).Get<Matrix4x4>();
			trans.push_back(Transform(mat));
		} else
			trans.push_back(Transform(Matrix4x4::MAT_IDENTITY));
	}

	ShapeModifierUPtr shape = std::make_unique<GroupShape>(meshes, trans);
	// Refine returns the Shape owning the produced mesh
	ShapeUPtr result = shape->Refine(scene);
	result->SetName(shapeName);
	auto &mesh = result->GetSubmeshes()[0].get();
	mesh.SetName(shapeName);
	mesh.SetShapeName(shapeName);
	return result;
}

// === Mesh-level modifiers (per-submesh Refine) ===
//
// Mesh-level modifiers (pointiness, subdiv-adaptive, simplify, harlequin,
// islandaov, randomtriangleaov, edgedetectoraov, bevel, cameraprojuv, ...) are
// applied PER SUBMESH of the source shape; the results are grouped into the
// result shape (named shapeName, or shapeName + index when the source has
// several submeshes). Per-submesh so that normals/UVs/colors/AOVs stay
// consistent within each submesh (discontinuity preservation). Returns one
// ShapeModifier per source submesh (in submesh order); the result assembly
// (Refine + grouping) is done by the caller.
std::vector<ShapeModifierUPtr> ApplyMeshModifiers(
	Scene &scene,
	const Properties &props,
	const std::string &shapeName,
	const std::string &shapeType,
	const std::string &propName,
	ShapeModifierSourceResolver &resolver
) {
	std::vector<ShapeModifierUPtr> modifiers;

	// pointiness
	if (shapeType == "pointiness") {
		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a pointiness shape: " + shapeName);

		const u_int aovIndex = props.Get(
			Property(propName + ".aovindex")(NULL_INDEX)
		).Get<u_int>();

		if ((aovIndex != NULL_INDEX) && (aovIndex >= EXTMESH_MAX_DATA_COUNT))
			throw std::runtime_error(
				"Pointiness aov index must be less than: "
				+ ToString(EXTMESH_MAX_DATA_COUNT)
			);

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<PointinessShape>(
				sm.get(),
				aovIndex
			));

	} else if (shapeType == "subdiv") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a subdiv shape: " + shapeName);

		const u_int maxLevel = props.Get(Property(propName + ".maxlevel")(2)).Get<u_int>();
		const float maxEdgeScreenSize = Max(
			props.Get(Property(propName + ".maxedgescreensize")(0.0)).Get<double>(),
			0.0
		);
		const float sharpnessThresholdRadians = props.Get(Property(propName + ".sharpnessthreshold")(0.512)).Get<double>();
		const float creaseWeight = props.Get(Property(propName + ".creaseweight")(10.0)).Get<double>();

		const std::string creasesProp = props.Get(Property(propName + ".creases")("computed")).Get<std::string>();
		SubdivCreaseMode creaseMode;
		if (creasesProp == "none")
			creaseMode = SubdivCreaseMode::NONE;
		else if (creasesProp == "imported")
			creaseMode = SubdivCreaseMode::IMPORTED;
		else if (creasesProp == "computed")
			creaseMode = SubdivCreaseMode::COMPUTED;
		else
			throw std::runtime_error("Unknown creases mode in a subdiv shape: " + creasesProp);

		// Material slot this shape serves when subdividing a multi-material
		// envelope (set by BlendLuxCore; -1 = keep all faces)
		const int matSlot = props.Get(Property(propName + ".matslot")(-1)).Get<int>();

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<SubdivShape>(
				//camera,
				CameraConstPtr(&scene.GetCamera()),
				sm.get(),
				maxLevel,
				maxEdgeScreenSize,
				sharpnessThresholdRadians,
				creaseWeight,
				creaseMode,
				matSlot
			));

	} else if (shapeType == "subdiv_old") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a subdiv_old shape: " + shapeName);

		const u_int maxLevel = props.Get(Property(propName + ".maxlevel")(2)).Get<u_int>();

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<SubdivOldShape>(
				sm.get(),
				maxLevel
			));

	} else if (shapeType == "harlequin") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error(
				"Unknown shape name in a harlequin shape: " + shapeName
			);

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<HarlequinShape>(
				sm.get()
			));

	} else if (shapeType == "simplify_old") {
		SDL_LOG("WARNING: the simplify_old shape type is deprecated, use simplify instead (shape: " << shapeName << ")");

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error(
				"Unknown shape name in a simplify_old shape: " + shapeName
			);

		const float target = props.Get(
			Property(propName + ".target")(.25f)
		).Get<double>();
		const float edgeScreenSize = Clamp(
			props.Get(Property(propName + ".edgescreensize")(0.0)).Get<double>(),
			0.0,
			1.0
		);
		const bool preserveBorder = props.Get(
			Property(propName + ".preserveborder")(false)
		).Get<bool>();

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<SimplifyShape>(
				CameraConstPtr(&scene.GetCamera()),
				sm.get(),
				target,
				edgeScreenSize,
				preserveBorder
			));

	// Note: "simplify" is NOT here -- it is a vertex-level modifier now
	// (handled in ApplyVertexModifiers, preserving points shared by several
	// submeshes). "simplify_old" stays mesh-level (deprecated).

	} else if (shapeType == "islandaov") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a islandaov shape: " + shapeName);

		const u_int dataIndex = Clamp(props.Get(Property(propName + ".dataindex")(0u)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<IslandAOVShape>(sm.get(), dataIndex));
	} else if (shapeType == "randomtriangleaov") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a randomtriangleaov shape: " + shapeName);

		const u_int srcDataIndex = Clamp(props.Get(Property(propName + ".srcdataindex")(0u)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);
		const u_int dstDataIndex = Clamp(props.Get(Property(propName + ".dstdataindex")(0u)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<RandomTriangleAOVShape>(sm.get(),
					srcDataIndex, dstDataIndex));
	} else if (shapeType == "edgedetectoraov") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a edgedetectoraov shape: " + shapeName);

		const u_int aovIndex0 = props.Get(Property(propName + ".aovindex0")(0)).Get<u_int>();
		if (aovIndex0 >= EXTMESH_MAX_DATA_COUNT)
			throw std::runtime_error("Edgedetectoraov aov index 0 must be less than: " + ToString(EXTMESH_MAX_DATA_COUNT));

		const u_int aovIndex1 = props.Get(Property(propName + ".aovindex1")(1)).Get<u_int>();
		if (aovIndex1 >= EXTMESH_MAX_DATA_COUNT)
			throw std::runtime_error("Edgedetectoraov aov index 1 must be less than: " + ToString(EXTMESH_MAX_DATA_COUNT));

		const u_int aovIndex2 = props.Get(Property(propName + ".aovindex2")(2)).Get<u_int>();
		if (aovIndex2 >= EXTMESH_MAX_DATA_COUNT)
			throw std::runtime_error("Edgedetectoraov aov index 2 must be less than: " + ToString(EXTMESH_MAX_DATA_COUNT));

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<EdgeDetectorAOVShape>(sm.get(),
					aovIndex0, aovIndex1, aovIndex2));
	} else if (shapeType == "bevel") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a bevel shape: " + shapeName);

		const float geometryBevel = props.Get(Property(propName + ".bevel.radius")(0.f)).Get<double>();

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<BevelShape>(sm.get(), geometryBevel));
	} else if (shapeType == "cameraprojuv") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!resolver.IsSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a cameraprojuv shape: " + shapeName);

		const u_int uvIndex = Clamp(props.Get(Property(propName + ".uvindex")(0)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);

		const Shape &srcShape = resolver.GetSourceShape(sourceMeshName);
		for (auto &sm : srcShape.GetSubmeshes())
			modifiers.push_back(std::make_unique<CameraProjUVShape>(sm.get(), uvIndex));
	} else
		throw std::runtime_error("Unknown shape type: " + shapeType);

	return modifiers;
}

// === Entry point of the shape modifier parser ===
//
// Dispatches a shape modifier to one of the category functions above based on
// its type: vertex-level (displacement, merge on distance, tessellate, subdiv
// uniform), group, or mesh-level (pointiness, subdiv-adaptive, simplify, ...).
// Declared a friend of Scene (see scene.h) so it can access Scene's private
// internals.
luxrays::ShapeUPtr CreateShapeModifier(
	Scene &scene,
	const std::string &shapeName,
	const Properties &props,
	const std::vector<ShapeUPtr> *blockShapes,
	const std::unordered_map<std::string, std::size_t> *blockIndex
) {
	const std::string propName = "scene.shapes." + shapeName;

	ShapeModifierSourceResolver resolver(scene, blockShapes, blockIndex);
	const std::string shapeType = props.Get(Property(propName + ".type")("mesh")).Get<std::string>();
	const std::string sourceName = props.Get(Property(propName + ".source")("")).Get<std::string>();

	// Group modifier (multi-source): handled separately.
	if (shapeType == "group")
		return ApplyGroupModifier(scene, props, shapeName, propName, resolver);

	// Vertex-level modifiers (displacement, merge on distance, tessellate,
	// subdiv-uniform, simplify): applied ONCE on the source Shape.
	if (shapeType == "displacement" || shapeType == "mergeondistance" || shapeType == "tessellate"
		|| shapeType == "simplify")
		return ApplyVertexModifiers(scene, props, shapeName, shapeType, propName, resolver);

	// Subdiv uniform path: Shape-level subdivision (subdiv applied ONCE on the
	// merged envelope of the source shape's submeshes). The adaptive path
	// (maxedgescreensize > 0) is a mesh-level modifier: fall through to
	// ApplyMeshModifiers.
	if (shapeType == "subdiv") {
		const u_int maxLevel = props.Get(Property(propName + ".maxlevel")(2)).Get<u_int>();
		const float maxEdgeScreenSize = Max(
			props.Get(Property(propName + ".maxedgescreensize")(0.0)).Get<double>(),
			0.0
		);
		if (maxEdgeScreenSize <= 0.f)
			return ApplyVertexModifiers(scene, props, shapeName, shapeType, propName, resolver);
	}

	// Mesh-level modifiers: applied per submesh of the source shape. The result
	// assembly (Refine + grouping) is done here; ApplyMeshModifiers returns one
	// ShapeModifier per source submesh (in submesh order).
	if (!resolver.IsSourceShapeDefined(sourceName))
		throw std::runtime_error("Unknown shape name in a " + shapeType + " shape: " + shapeName);

	std::vector<ShapeModifierUPtr> modifiers = ApplyMeshModifiers(
		scene, props, shapeName, shapeType, propName, resolver
	);
	const Shape &srcShape = resolver.GetSourceShape(sourceName);
	const bool single = srcShape.GetSubmeshCount() == 1;
	// Refine every per-submesh modifier result (parallel, disjoint slots: each
	// modifier is refined exactly once, into subs[i])
	std::vector<ShapeUPtr> subs(modifiers.size());
	tbb::parallel_for(tbb::blocked_range<size_t>(0, modifiers.size()),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i)
				subs[i] = modifiers[i]->Refine(scene);
		});
	size_t totalVerts = 0;
	for (const auto &sub : subs)
		totalVerts += sub->GetVertices().Count();
	// Merge all the result sub-shape buffers into ONE canonical buffer owned
	// by the result Shape: a registered submesh's vertex map must index the
	// Shape's buffer (a mesh never owns its points directly)
	luxrays::VertexBuffer merged(totalVerts);
	{
		size_t offset = 0;
		for (const auto &sub : subs) {
			const auto srcVerts = sub->GetVertices();
			for (size_t i = 0; i < srcVerts.Count(); ++i)
				merged[offset + i] = srcVerts[i];
			offset += srcVerts.Count();
		}
	}
	auto result = std::make_unique<Shape>(shapeName, std::move(merged));
	// Buffer offset of each sub-shape in the merged buffer (serial prefix sum)
	std::vector<size_t> offsets(subs.size());
	{
		size_t offset = 0;
		for (size_t i = 0; i < subs.size(); ++i) {
			offsets[i] = offset;
			offset += subs[i]->GetVertices().Count();
		}
	}
	// Rebase each submesh on the result Shape (parallel, disjoint slots), then
	// register serially in source order
	std::vector<luxrays::ExtTriangleMeshUPtr> meshes(subs.size());
	tbb::parallel_for(tbb::blocked_range<size_t>(0, subs.size()),
		[&](const tbb::blocked_range<size_t> &r) {
			for (size_t i = r.begin(); i < r.end(); ++i) {
				auto &srcMesh = subs[i]->GetSubmeshes()[0].get();
				const size_t offset = offsets[i];
				// Compose the submesh's own map (into its sub-shape buffer) with
				// the buffer offset -> a map into the result Shape's buffer
				const std::vector<u_int> &ownMap = srcMesh.GetVertexMap();
				std::vector<u_int> map(ownMap.size());
				for (size_t l = 0; l < ownMap.size(); ++l)
					map[l] = ownMap[l] + (u_int)offset;
				// Rebuild the submesh on the result Shape (compacted)
				auto mesh = MakeCompactView(srcMesh, *result, map, (u_int)offset);
				mesh->SetName(single ? shapeName : shapeName + "i" + ToString(i));
				mesh->SetShapeName(shapeName);
				meshes[i] = std::move(mesh);
			}
		});
	for (auto &mesh : meshes)
		result->AddSubmesh(std::move(mesh));

	return result;
}
}  // namespace slg

// Parse a data-importing shape: it builds a Shape directly from external data
// (a PLY file, inlined vertices/faces, or a strands file) and needs no source
// Shape. Unlike modifiers, it is applied ONCE and produces a single result
// submesh named after the shape. It is a free function (not a Scene method):
// it builds a Shape directly from external data (PLY, inlined vertices/faces,
// or strands) and needs no source Shape. It calls the free CreateInlinedShape
// helper (declared in shape.h) for inlined meshes.
luxrays::ShapeUPtr ParseDataImportingShape(
	Scene &scene, const std::string &shapeName, const luxrays::Properties &props
) {
	const std::string propName = "scene.shapes." + shapeName;
	const std::string shapeType =
		props.Get(Property(propName + ".type")("mesh")).Get<std::string>();

	ShapeModifierUPtr shape;

	if (shapeType == "mesh") {

		auto meshShape = std::make_unique<MeshShape>(
			SLG_FileNameResolver.ResolveFile(
				props.Get(Property(propName + ".ply")("")).Get<std::string>())
		);

		if (props.IsDefined(propName + ".transformation")) {
			// Apply the transformation
			const Matrix4x4 mat = props.Get(Property(propName +
					".transformation")(Matrix4x4::MAT_IDENTITY)).Get<Matrix4x4>();
			meshShape->ApplyTransform(Transform(mat));
		} else {
			const Matrix4x4 mat = props.Get(Property(propName +
				".appliedtransformation")(Matrix4x4::MAT_IDENTITY)).Get<Matrix4x4>();
			meshShape->SetLocal2World(Transform(mat));
		}

		shape = std::move(meshShape);

	} else if (shapeType == "inlinedmesh") {

		auto meshShape = std::make_unique<MeshShape>(
			CreateInlinedShape(shapeName, propName, props)
		);

		if (props.IsDefined(propName + ".transformation")) {
			// Apply the transformation
			const Matrix4x4 mat = props.Get(Property(propName +
					".transformation")(Matrix4x4::MAT_IDENTITY)).Get<Matrix4x4>();
			meshShape->ApplyTransform(Transform(mat));
		} else {
			const Matrix4x4 mat = props.Get(Property(propName +
				".appliedtransformation")(Matrix4x4::MAT_IDENTITY)).Get<Matrix4x4>();
			meshShape->SetLocal2World(Transform(mat));
		}

		shape = std::move(meshShape);

	} else if (shapeType == "strands") {

		const auto fileName = SLG_FileNameResolver.ResolveFile(
			props.Get(Property(propName + ".file")("strands.hair")).Get<std::string>()
		);

		// For compatibility with the past
		std::string tessellationTypeStr = props.Get(
			Property(propName + ".tesselation.type")("ribbon")
		).Get<std::string>();
		tessellationTypeStr = props.Get(
			Property(propName + ".tessellation.type")(tessellationTypeStr)
		).Get<std::string>();

		StrendsShape::TessellationType tessellationType;
		if (tessellationTypeStr == "ribbon")
			tessellationType = StrendsShape::TESSEL_RIBBON;
		else if (tessellationTypeStr == "ribbonadaptive")
			tessellationType = StrendsShape::TESSEL_RIBBON_ADAPTIVE;
		else if (tessellationTypeStr == "solid")
			tessellationType = StrendsShape::TESSEL_SOLID;
		else if (tessellationTypeStr == "solidadaptive")
			tessellationType = StrendsShape::TESSEL_SOLID_ADAPTIVE;
		else
			throw std::runtime_error("Tessellation type unknown: " + tessellationTypeStr);

		// For compatibility with the past
		u_int adaptiveMaxDepth = Max(
			0,
			props.Get(
				Property(propName + ".tesselation.adaptive.maxdepth")(8)
			).Get<int>()
		);
		adaptiveMaxDepth = Max(
			0,
			props.Get(
				Property(propName + ".tessellation.adaptive.maxdepth")(adaptiveMaxDepth)
			).Get<int>()
		);
		// For compatibility with the past
		float adaptiveError = props.Get(Property(propName + ".tesselation.adaptive.error")(.1f)).Get<double>();
		adaptiveError = props.Get(Property(propName + ".tessellation.adaptive.error")(adaptiveError)).Get<double>();

		// For compatibility with the past
		u_int solidSideCount = Max(0, props.Get(Property(propName + ".tesselation.solid.sidecount")(3)).Get<int>());
		solidSideCount = Max(0, props.Get(Property(propName + ".tessellation.solid.sidecount")(solidSideCount)).Get<int>());
		// For compatibility with the past
		bool solidCapBottom = props.Get(Property(propName + ".tesselation.solid.capbottom")(false)).Get<bool>();
		solidCapBottom = props.Get(Property(propName + ".tessellation.solid.capbottom")(solidCapBottom)).Get<bool>();
		// For compatibility with the past
		bool solidCapTop = props.Get(Property(propName + ".tesselation.solid.captop")(false)).Get<bool>();
		solidCapTop = props.Get(Property(propName + ".tessellation.solid.captop")(solidCapTop)).Get<bool>();
		// For compatibility with the past
		bool useCameraPosition = props.Get(Property(propName + ".tesselation.usecameraposition")(false)).Get<bool>();
		useCameraPosition = props.Get(Property(propName + ".tessellation.usecameraposition")(useCameraPosition)).Get<bool>();

		luxrays::cyHairFile strandsFile;
		const int strandsCount = strandsFile.LoadFromFile(fileName.c_str());
		if (strandsCount <= 0)
			throw std::runtime_error("Unable to read strands file: " + fileName);

		shape = std::make_unique<StrendsShape>(
			scene,
			&strandsFile, tessellationType,
			adaptiveMaxDepth, adaptiveError,
			solidSideCount, solidCapBottom, solidCapTop,
			useCameraPosition
		);

	} else
		throw std::runtime_error("Unknown shape type: " + shapeType);

	// Refine returns the Shape owning the produced mesh
	ShapeUPtr result = shape->Refine(scene);
	result->SetName(shapeName);
	auto &mesh = result->GetSubmeshes()[0].get();
	mesh.SetName(shapeName);
	mesh.SetShapeName(shapeName);
	return result;
}

// Entry point of the shape parser. Inherited from the original design, the
// Scene Description Language makes no distinction between genuine shapes
// (inlined mesh, strands, group), which provide the geometry, and shape
// modifiers (subdiv, simplify, ...), which transform it. As a result, this
// method parses the genuine shapes (routed to the free ParseDataImportingShape
// helper) and applies the shape modifiers (handled by the free CreateShapeModifier
// helper, the only free parser helper declared a friend of Scene).
//
// Inherited from the original design, the Scene Description Language makes
// no distinction between genuine shapes (inlined mesh, strands, group),
// which provide the geometry, and shape modifiers (subdiv, simplify, ...),
// which transform it. As a result, ParseShapes is responsible for both:
// parsing the genuine shapes and applying the shape modifiers.
void Scene::ParseShapes(const Properties &props) {
	std::vector<std::string> shapeKeys = props.GetAllUniqueSubNames("scene.shapes");
	if (shapeKeys.size() == 0) {
		// There are not shape definitions
		return;
	}

	// Validate the names serially first, so the reported error is the same
	// as in the serial version
	const std::size_t shapeTotal = shapeKeys.size();
	std::vector<std::string> shapeNames(shapeTotal);
	std::unordered_map<std::string, std::size_t> shapeIndex;
	for (std::size_t i = 0; i < shapeTotal; ++i) {
		shapeNames[i] = Property::ExtractField(shapeKeys[i], 2);
		if (shapeNames[i] == "")
			throw std::runtime_error("Syntax error in shape definition: " + shapeNames[i]);
		shapeIndex[shapeNames[i]] = i;
	}

	// Detect groups
	// A shape may reference as source another shape of this same block.
	// Record those intra-block dependencies as index lists (the graph is
	// acyclic: a shape can never be its own ancestor).
	std::vector<std::vector<std::size_t>> deps(shapeTotal);
	for (std::size_t i = 0; i < shapeTotal; ++i) {
		const std::string propName = "scene.shapes." + shapeNames[i];
		const std::string shapeType = props.Get(Property(propName + ".type")("mesh")).Get<std::string>();
		if (shapeType == "group") {
			for(const std::string &subKey: props.GetAllUniqueSubNames(propName, true)) {
				const std::string name = props.Get(Property(propName + "." +
					Property::ExtractField(subKey, 3) + ".shape")("shape")).Get<std::string>();
				const auto it = shapeIndex.find(name);
				if (it != shapeIndex.end() && it->second != i)
					deps[i].push_back(it->second);
			}
		} else {
			const std::string source = props.Get(Property(propName + ".source")("")).Get<std::string>();
			const auto it = shapeIndex.find(source);
			if (it != shapeIndex.end() && it->second != i)
				deps[i].push_back(it->second);
		}
	}

	// Core treatment
	//
	// Create the shapes in parallel with TBB: this is the expensive part
	// (PLY loading, pointiness, subdivision, simplify...). Intra-block
	// sources are created recursively first, memoized per shape. Everything
	// CreateShape touches at this point is read-only (camera, ext mesh
	// cache, properties) or already internally synchronized (GetTexture
	// via texDefMtx, the subdiv envelope cache). The DefineMesh calls stay
	// serial, in the original key order, so mesh insertion order -- and
	// therefore mesh indices -- are unchanged.
	std::vector<ShapeUPtr> shapes(shapeTotal);
	std::vector<std::mutex> shapeMutexes(shapeTotal);
	std::function<void(std::size_t)> createShape = [&](std::size_t i) {
		std::lock_guard<std::mutex> lock(shapeMutexes[i]);
		if (shapes[i])
			return;
		for (std::size_t d: deps[i])
			createShape(d);
		// Data-importing shapes (mesh, inlined mesh, strands) build a Shape
		// directly from external data and need no source Shape: they are
		// routed to ParseDataImportingShape. Everything else is a shape
		// modifier, handled by CreateShapeModifier.
		const std::string shapeType = props.Get(
			Property("scene.shapes." + shapeNames[i] + ".type")("mesh")
		).Get<std::string>();
		if (shapeType == "mesh" || shapeType == "inlinedmesh" || shapeType == "strands")
			shapes[i] = ParseDataImportingShape(*this, shapeNames[i], props);
		else
			shapes[i] = CreateShapeModifier(*this, shapeNames[i], props, &shapes, &shapeIndex);
	};
	// Main loop on shapes
	tbb::parallel_for(tbb::blocked_range<std::size_t>(0, shapeTotal),
		[&](const tbb::blocked_range<std::size_t> &r) {
			for (std::size_t i = r.begin(); i < r.end(); ++i)
				createShape(i);
		});

	const double startTime = WallClockTime();
	double lastPrint = startTime;
	u_int shapeCount = 0;
	for (std::size_t i = 0; i < shapeTotal; ++i) {
		// Define the result shape first (the submesh meshes reference it),
		// then the result submesh meshes (serial, in the original key order,
		// so mesh indices are unchanged)
		ShapeUPtr &shape = shapes[i];
		auto meshes = shape->ReleaseOwnedMeshes();
		DefineShape(std::move(shape));
		for (auto &mesh : meshes)
			DefineMesh(std::move(mesh));
		++shapeCount;

		const double now = WallClockTime();
		if (now - lastPrint > 2.0) {
			SDL_LOG("Shape count: " << shapeCount << " ("
				<< (boost::format("%.3f") % (now - startTime)) << " secs)");
			lastPrint = now;
		}
	}
	SDL_LOG("Shape count: " << shapeCount << " ("
		<< (boost::format("%.3f") % (WallClockTime() - startTime)) << " secs)");

#ifndef NDEBUG
	ListShapes();
#endif

	editActions.AddActions(GEOMETRY_EDIT);
}


// vim: autoindent noexpandtab tabstop=4 shiftwidth=4
