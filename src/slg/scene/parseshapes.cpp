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

// Entry point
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
			shapes[i] = ParseDataImportingShape(shapeNames[i], props);
		else
			shapes[i] = CreateShapeModifier(shapeNames[i], props, &shapes, &shapeIndex);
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
		// Define the result submesh meshes (serial, in the original key
		// order, so mesh indices are unchanged), then the result shape
		ShapeUPtr &shape = shapes[i];
		for (auto &mesh : shape->ReleaseOwnedMeshes())
			DefineMesh(std::move(mesh));
		DefineShape(std::move(shape));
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

	editActions.AddActions(GEOMETRY_EDIT);
}

ShapeUPtr Scene::CreateInlinedShape(const std::string &shapeName, const std::string &propName, const Properties &props) {
	// The mesh definition is in-lined
	u_int pointsSize;
	VertexBuffer points;
	if (props.IsDefined(propName + ".vertices")) {
		Property prop = props.Get(propName + ".vertices");
		if ((prop.GetSize() == 0) || (prop.GetSize() % 3 != 0))
			throw std::runtime_error("Wrong shape vertex list length: " + shapeName);

		pointsSize = prop.GetSize() / 3;
		points.Allocate(pointsSize);
		for (u_int i = 0; i < pointsSize; ++i) {
			const u_int index = i * 3;
			points[i] = Point(prop.Get<double>(index), prop.Get<double>(index + 1), prop.Get<double>(index + 2));
		}
	} else
		throw std::runtime_error("Missing shape vertex list: " + shapeName);

	u_int trisSize;
	TriangleBuffer tris;
	if (props.IsDefined(propName + ".faces")) {
		Property prop = props.Get(propName + ".faces");
		if ((prop.GetSize() == 0) || (prop.GetSize() % 3 != 0))
			throw std::runtime_error("Wrong shape face list length: " + shapeName);

		trisSize = prop.GetSize() / 3;
		tris.Allocate(trisSize);
		for (std::size_t i = 0; i < trisSize; ++i) {
			const std::size_t index = i * 3;
			tris[i] = Triangle(prop.Get<u_int>(index), prop.Get<u_int>(index + 1), prop.Get<u_int>(index + 2));
		}
	} else {
		throw std::runtime_error("Missing shape face list: " + shapeName);
	}

	NormalBuffer normals;
	if (props.IsDefined(propName + ".normals")) {
		Property prop = props.Get(propName + ".normals");
		if ((prop.GetSize() == 0) || (prop.GetSize() / 3 != pointsSize))
			throw std::runtime_error("Wrong shape normal list length: " + shapeName);

		normals.Allocate(pointsSize);
		for (auto i = 0; i < pointsSize; ++i) {
			const auto index = i * 3;
			normals[i] = Normal(prop.Get<double>(index), prop.Get<double>(index + 1), prop.Get<double>(index + 2));
		}
	}

	ExtMeshProp<UV>::Layer uvs = nullptr;
	if (props.IsDefined(propName + ".uvs")) {
		Property prop = props.Get(propName + ".uvs");
		if ((prop.GetSize() == 0) || (prop.GetSize() / 2 != pointsSize))
			throw std::runtime_error("Wrong shape uv list length: " + shapeName);

		uvs = std::make_shared<UV[]>(pointsSize);
		for (u_int i = 0; i < pointsSize; ++i) {
			const u_int index = i * 2;
			uvs[i] = UV(prop.Get<double>(index), prop.Get<double>(index + 1));
		}
	}

	auto shape = std::make_unique<Shape>(shapeName, std::move(points));
	auto mesh = std::make_unique<ExtTriangleMesh>(
		*shape, std::move(tris), std::move(normals), uvs
	);
	shape->AddSubmesh(std::move(mesh));
	return shape;
}

// Data-importing shapes: they build a Shape directly from external data (a
// PLY file, inlined vertices/faces, a strands file) and need no source Shape.
// Unlike the modifiers, they are applied ONCE and produce a single result
// submesh named after the shape. The mesh-level ShapeModifiers (MeshShape,
// StrandsShape) build their mesh into their own 'shape'/'mesh' members and
// ShapeModifier::Refine() wraps it into the returned Shape.
ShapeUPtr Scene::ParseDataImportingShape(
	const std::string &shapeName,
	const Properties &props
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
			*this,
			&strandsFile, tessellationType,
			adaptiveMaxDepth, adaptiveError,
			solidSideCount, solidCapBottom, solidCapTop,
			useCameraPosition
		);

	} else
		throw std::runtime_error("Unknown shape type: " + shapeType);

	// Refine returns the Shape owning the produced mesh
	ShapeUPtr result = shape->Refine(*this);
	result->SetName(shapeName);
	auto &mesh = result->GetSubmeshes()[0].get();
	mesh.SetName(shapeName);
	mesh.SetShapeName(shapeName);
	return result;
}

ShapeUPtr Scene::CreateShapeModifier(
	const std::string &shapeName,
	const Properties &props,
	const std::vector<ShapeUPtr> *blockShapes,
	const std::unordered_map<std::string, std::size_t> *blockIndex
) {
	const std::string propName = "scene.shapes." + shapeName;

	// Shape modifiers take one or several source Shapes. They are organized
	// into three sub-categories, each with a distinct API:
	//   * Vertex-level (ApplyToShape): operate ONCE on the source Shape's
	//     common point buffer (displacement, merge on distance, tessellate,
	//     subdiv uniform). Implemented as static XShape::ApplyToShape.
	//   * Group (multi-source): aggregate the submeshes of several source
	//     shapes into one merged result submesh (built and refined once).
	//   * Mesh-level (per-submesh Refine): operate per submesh of the source
	//     shape, grouping the results (pointiness, subdiv adaptive, simplify,
	//     harlequin, AOV shapes, bevel, cameraprojuv). Per-submesh so that
	//     normals/UVs/colors/AOVs stay consistent within each submesh
	//     (discontinuity preservation).

	// The source of a shape modifier is a Shape (a group of submeshes), not
	// a submesh. Source shapes of the same ParseShapes block being created
	// in parallel are resolved from blockShapes (only already-created
	// ones); the rest come from the shape cache
	// A source name may also be a mesh name (e.g. old scene files): resolve
	// it through the mesh's shape name
	auto resolveSourceShapeName = [&](const std::string &name) -> std::string {
		if (shapeDefs.IsShapeDefined(name))
			return name;
		if (extMeshCache.IsExtMeshDefined(name)) {
			const auto &mesh = extMeshCache.GetExtMesh(name);
			const std::string &meshShapeName =
				mesh.GetShapeName().empty() ? name : mesh.GetShapeName();
			if (shapeDefs.IsShapeDefined(meshShapeName))
				return meshShapeName;
		}
		return name;
	};
	auto isSourceShapeDefined = [&](const std::string &name) {
		if (blockIndex) {
			const auto it = blockIndex->find(name);
			if (it != blockIndex->end())
				return (*blockShapes)[it->second] != nullptr;
		}
		return shapeDefs.IsShapeDefined(resolveSourceShapeName(name));
	};
	auto getSourceShape = [&](const std::string &name) -> Shape& {
		if (blockIndex) {
			const auto it = blockIndex->find(name);
			if (it != blockIndex->end() && (*blockShapes)[it->second])
				return *(*blockShapes)[it->second];
		}
		return shapeDefs.GetShape(resolveSourceShapeName(name));
	};

	// Get the shape type
	const std::string shapeType = props.Get(Property(propName + ".type")("mesh")).Get<std::string>();
	const std::string sourceName = props.Get(Property(propName + ".source")("")).Get<std::string>();

	// === Vertex-level modifiers (ApplyToShape) ===
	//
	// Vertex-level modifiers (displacement, merge on distance) are applied
	// ONCE on the source shape, on its common point buffer: all the result
	// submeshes share the same displaced/welded buffer, so shared edges stay
	// welded (watertight). They are implemented as static XShape::ApplyToShape
	// and return a Shape directly.
	if (shapeType == "displacement") {
		if (!isSourceShapeDefined(sourceName))
			throw std::runtime_error("Unknown shape name in a displacement shape: " + shapeName);

		auto& tex = GetTexture(props.Get(Property(propName + ".map")(0.f)));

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
			getSourceShape(sourceName),
			tex,
			params,
			shapeName
		);
	}

	if (shapeType == "mergeondistance") {
		if (!isSourceShapeDefined(sourceName))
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
			getSourceShape(sourceName),
			tolerance,
			importNormals,
			shapeName
		);
	}

	if (shapeType == "tessellate") {

		const std::string sourceName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!isSourceShapeDefined(sourceName))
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
			getSourceShape(sourceName),
			rate,
			interpolatedNormals,
			shapeName
		);
	}

	if (shapeType == "subdiv") {

		const u_int maxLevel = props.Get(Property(propName + ".maxlevel")(2)).Get<u_int>();
		const float maxEdgeScreenSize = Max(
			props.Get(Property(propName + ".maxedgescreensize")(0.0)).Get<double>(),
			0.0
		);

		if (maxEdgeScreenSize <= 0.f) {
			// Uniform path: Shape-level subdivision. The merged envelope of
			// the source shape's submeshes is subdivided ONCE (cached on the
			// source Shape), then the result is split back per source submesh
			// (or per material slot when matslot is set).
			if (!isSourceShapeDefined(sourceName))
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
				getSourceShape(sourceName),
				maxLevel,
				sharpnessThresholdRadians,
				creaseWeight,
				creaseMode,
				matSlot,
				shapeName
			);
		}
		// Adaptive path (maxedgescreensize): handled per submesh below
	}

	// Mesh-level modifiers are applied per submesh of the source shape; the
	// results are grouped into the result shape
	auto createModifier = [&](ExtTriangleMesh *srcMesh) -> ShapeModifierUPtr {
	ShapeModifierUPtr shape;

	if (shapeType == "pointiness") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a pointiness shape: " + shapeName);

		const u_int aovIndex = props.Get(
			Property(propName + ".aovindex")(NULL_INDEX)
		).Get<u_int>();

		if ((aovIndex != NULL_INDEX) && (aovIndex >= EXTMESH_MAX_DATA_COUNT))
			throw std::runtime_error(
				"Pointiness aov index must be less than: "
				+ ToString(EXTMESH_MAX_DATA_COUNT)
			);

		shape = std::make_unique<PointinessShape>(
			*srcMesh,
			aovIndex
		);

	} else if (shapeType == "subdiv") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!isSourceShapeDefined(sourceMeshName))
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

		shape = std::make_unique<SubdivShape>(
			//camera,
			CameraPtr(&GetCamera()),
			*srcMesh,
			maxLevel,
			maxEdgeScreenSize,
			sharpnessThresholdRadians,
			creaseWeight,
			creaseMode,
			matSlot
		);

	} else if (shapeType == "subdiv_old") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();

		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a subdiv_old shape: " + shapeName);

		const u_int maxLevel = props.Get(Property(propName + ".maxlevel")(2)).Get<u_int>();

		shape = std::make_unique<SubdivOldShape>(
			*srcMesh,
			maxLevel
		);

	} else if (shapeType == "harlequin") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error(
				"Unknown shape name in a harlequin shape: " + shapeName
			);

		shape = std::make_unique<HarlequinShape>(
			*srcMesh
		);

	} else if (shapeType == "simplify_old") {
		SDL_LOG("WARNING: the simplify_old shape type is deprecated, use simplify instead (shape: " << shapeName << ")");

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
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

		shape = std::make_unique<SimplifyShape>(
			CameraPtr(&GetCamera()),
			*srcMesh,
			target,
			edgeScreenSize,
			preserveBorder
		);

	} else if (shapeType == "simplify") {
		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error(
				"Unknown shape name in a simplify shape: " + shapeName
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

		shape = std::make_unique<SimplifyShape2>(
			CameraPtr(&GetCamera()),
			*srcMesh,
			target,
			edgeScreenSize,
			preserveBorder
		);

	} else if (shapeType == "islandaov") {

		const std::string sourceMeshName = props.Get(
			Property(propName + ".source")("")
		).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a islandaov shape: " + shapeName);

		const u_int dataIndex = Clamp(props.Get(Property(propName + ".dataindex")(0u)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);
		
		shape = std::make_unique<IslandAOVShape>(*srcMesh, dataIndex);
	} else if (shapeType == "randomtriangleaov") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a randomtriangleaov shape: " + shapeName);

		const u_int srcDataIndex = Clamp(props.Get(Property(propName + ".srcdataindex")(0u)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);
		const u_int dstDataIndex = Clamp(props.Get(Property(propName + ".dstdataindex")(0u)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);

		shape = std::make_unique<RandomTriangleAOVShape>(*srcMesh,
				srcDataIndex, dstDataIndex);
	} else if (shapeType == "edgedetectoraov") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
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

		shape = std::make_unique<EdgeDetectorAOVShape>(*srcMesh,
				aovIndex0, aovIndex1, aovIndex2);
	} else if (shapeType == "bevel") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a bevel shape: " + shapeName);

		const float geometryBevel = props.Get(Property(propName + ".bevel.radius")(0.f)).Get<double>();

		shape = std::make_unique<BevelShape>(*srcMesh, geometryBevel);
	} else if (shapeType == "cameraprojuv") {
		const std::string sourceMeshName = props.Get(Property(propName + ".source")("")).Get<std::string>();
		if (!isSourceShapeDefined(sourceMeshName))
			throw std::runtime_error("Unknown shape name in a cameraprojuv shape: " + shapeName);

		const u_int uvIndex = Clamp(props.Get(Property(propName + ".uvindex")(0)).Get<u_int>(), 0u, EXTMESH_MAX_DATA_COUNT);

		shape = std::make_unique<CameraProjUVShape>(*srcMesh, uvIndex);
	} else

		throw std::runtime_error("Unknown shape type: " + shapeType);

	return shape;
	};

	// === Group modifier (multi-source) ===
	//
	// A group aggregates the submeshes of several source shapes into a single
	// merged result submesh (named after the group). Its members are listed
	// inline (not through a single .source). It is built once and refined once.
	if (shapeType == "group") {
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
			if (!isSourceShapeDefined(name))
				throw std::runtime_error(
					"Unknown shape name in a group shape " + shapeName + ": " + name
				);

			for (auto &sub : getSourceShape(name).GetSubmeshes())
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
		ShapeUPtr result = shape->Refine(*this);
		result->SetName(shapeName);
		auto &mesh = result->GetSubmeshes()[0].get();
		mesh.SetName(shapeName);
		mesh.SetShapeName(shapeName);
		return result;
	}

	// === Mesh-level modifiers (per-submesh Refine) ===
	//
	// Mesh-level modifiers (pointiness, subdiv-adaptive, simplify, harlequin,
	// islandaov, randomtriangleaov, edgedetectoraov, bevel, cameraprojuv, ...)
	// are applied PER SUBMESH of the source shape; the results are grouped into
	// the result shape (named shapeName, or shapeName + index when the source
	// has several submeshes). Per-submesh so that normals/UVs/colors/AOVs stay
	// consistent within each submesh (discontinuity preservation).
	if (!isSourceShapeDefined(sourceName))
		throw std::runtime_error("Unknown shape name in a " + shapeType + " shape: " + shapeName);
	Shape &srcShape = getSourceShape(sourceName);
	const bool single = srcShape.GetSubmeshCount() == 1;
	ShapeUPtr result;
	u_int k = 0;
	for (auto &sm : srcShape.GetSubmeshes()) {
		ShapeModifierUPtr shape = createModifier(&sm.get());
		ShapeUPtr sub = shape->Refine(*this);
		auto &mesh = sub->GetSubmeshes()[0].get();
		mesh.SetName(single ? shapeName : shapeName + "i" + ToString(k));
		mesh.SetShapeName(shapeName);
		if (!result) {
			result = std::move(sub);
			result->SetName(shapeName);
		} else {
			// Adopt the whole sub-shape: its mesh becomes a submesh of the
			// result shape and the sub-shape is kept alive (the mesh
			// references it through Mesh::GetShape())
			result->AddSubmesh(std::move(sub));
		}
		++k;
	}

	return result;
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4
