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

#include <cmath>
#include <limits>

#include "luxrays/core/epsilon.h"
#include "slg/bsdf/bsdf.h"
#include "slg/lights/spherelight.h"

using namespace std;
using namespace luxrays;
using namespace slg;

//------------------------------------------------------------------------------
// SphereLight
//------------------------------------------------------------------------------

SphereLight::SphereLight() : PointLight(), radius(1.f) {
}

SphereLight::~SphereLight() {
}

void SphereLight::Preprocess() {
	PointLight::Preprocess();

	invArea = 1. / (4. * M_PI * static_cast<double>(radius) * radius);
}

namespace {

struct SphereCone {
	double x, y, z, distance, cap;

	double PdfW() const {
		return cap > 0. ? 1. / (2. * M_PI * cap) : 0.;
	}
};

SphereCone GetSphereCone(const Point &center, const Point &receiver, const double radius) {
	const double x = static_cast<double>(center.x) - receiver.x;
	const double y = static_cast<double>(center.y) - receiver.y;
	const double z = static_cast<double>(center.z) - receiver.z;
	const double distance = sqrt(x * x + y * y + z * z);
	if (!(radius > 0. && distance > radius))
		return {x, y, z, distance, 0.};

	const double ratio = radius / distance;
	const double sinThetaMaxSquared = ratio * ratio;
	// Rationalized 1 - cos(thetaMax), including when cos(thetaMax) rounds to one.
	const double cap = sinThetaMaxSquared / (1. + sqrt(1. - sinThetaMaxSquared));
	return {x, y, z, distance, cap};
}

}

double SphereLight::DirectPdfW(const Point &receiver) const {
	return GetSphereCone(absolutePos, receiver, radius).PdfW();
}

double SphereLight::EmissionPdfWOverCosine() const {
	return invArea * static_cast<double>(INV_PI);
}

Spectrum SphereLight::Emit(SceneConstRef scene,
		const float time, const float u0, const float u1,
		const float u2, const float u3, const float passThroughEvent,
		Ray &ray, float &emissionPdfW,
		float *directPdfA, float *cosThetaAtLight) const {
	const Vector normal = UniformSampleSphere(u0, u1);
	const Point rayOrig = absolutePos + radius * normal;

	// Build a local coordinate system
	Frame localFrame(normal);

	// The direction expressed relative to local coordinate system
	Vector localDirOut = CosineSampleHemisphere(u2, u3, &emissionPdfW);
	// Cannot really not emit the particle, so just bias it to the correct angle
	localDirOut.z = Max(localDirOut.z, DEFAULT_COS_EPSILON_STATIC);

	emissionPdfW *= invArea;

	// The direction expressed relative to global coordinate system
	const Vector rayDir = localFrame.ToWorld(localDirOut);

	if (directPdfA)
		*directPdfA =  invArea;

	if (cosThetaAtLight)
		*cosThetaAtLight = CosTheta(localDirOut);

	ray.Update(rayOrig, rayDir, time);

	return emittedFactor * invArea * CosTheta(localDirOut) * INV_PI;
}

Spectrum SphereLight::Illuminate(SceneConstRef scene, const BSDF &bsdf,
		const float time, const float u0, const float u1, const float passThroughEvent,
        Ray &shadowRay, float &directPdfW,
		float *emissionPdfW, float *cosThetaAtLight) const {
	const Point &receiver = bsdf.hitPoint.p;
	const SphereCone cone = GetSphereCone(absolutePos, receiver, radius);
	const double pdf = cone.PdfW();
	if (!(pdf > 0.) || pdf > numeric_limits<float>::max())
		return Spectrum();

	// Sample in 1 - cos(theta) so small angles retain their transverse component.
	const double delta = cone.cap * u0;
	const double cosTheta = 1. - delta;
	const double sinTheta = sqrt(delta * (2. - delta));
	const double phi = 2. * M_PI * u1;
	const Frame frame(Vector(cone.x / cone.distance, cone.y / cone.distance, cone.z / cone.distance));
	const Vector direction = frame.ToWorld(Vector(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta));

	// Solve the near intersection in the sampled cone's coordinates. The
	// factored discriminant avoids subtracting two nearly equal distances.
	const double lightCos = sqrt((1. - u0) * (2. - cone.cap * (1. + u0)) / (2. - cone.cap));
	const double ratio = radius / cone.distance;
	const double distance = (cone.distance - radius) * ((1. + ratio) / (cosTheta + ratio * lightCos));
	const Point origin = bsdf.GetRayOrigin(direction);
	const float end = static_cast<float>(distance - Dot(origin - receiver, direction));
	if (!(end > 0.f) || !isfinite(end))
		return Spectrum();

	shadowRay = Ray(origin, direction, 0.f, end, time);
	directPdfW = static_cast<float>(pdf);
	if (cosThetaAtLight)
		*cosThetaAtLight = static_cast<float>(lightCos);
	if (emissionPdfW)
		*emissionPdfW = static_cast<float>(EmissionPdfWOverCosine() * lightCos);

	return emittedFactor * invArea * INV_PI;
}

PropertiesUPtr SphereLight::ToProperties(const ImageMapCache &imgMapCache, const bool useRealFileName) const {
	const string prefix = "scene.lights." + GetName();
	PropertiesUPtr props = PointLight::ToProperties(imgMapCache, useRealFileName);

	props->Set(Property(prefix + ".type")("sphere"));
	props->Set(Property(prefix + ".radius")(radius));

	return props;
}
// vim: autoindent noexpandtab tabstop=4 shiftwidth=4
