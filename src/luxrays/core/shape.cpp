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

#include "luxrays/core/shape.h"

using namespace luxrays;

void Shape::ApplyTransform(const Transform &trans) {
	// Copy-on-write: the vertex storage may be shared with other Shapes
	// (copying a Buffer shares the storage), and shared content must never
	// be modified in place
	if (vertices.IsShared()) {
		VertexBuffer copy;
		copy.Allocate(vertices.Count());
		copy.Set(vertices);
		vertices = std::move(copy);
	}

	for (size_t i = 0; i < vertices.Count(); ++i)
		vertices[i] *= trans;

	// Propagate the transform to all the submeshes (vertex normals,
	// triangle normals, area and bbox caches are refreshed by the meshes)
	for (auto &sm : submeshes)
		sm.get().OnShapeTransformed(trans);
}



luxrays::ShapeUPtr luxrays::CreateInlinedShape(const std::string &shapeName, const std::string &propName, const Properties &props) {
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

// vim: autoindent noexpandtab tabstop=4 shiftwidth=4
