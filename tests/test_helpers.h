#pragma once

#include "image_buffer.h"
#include "vulkan_renderer.h"

#include <QFile>
#include <QFloat16>
#include <QString>
#include <QtEnvironmentVariables>
#include <QTest>

#include <lcms2.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

// Skips a test that needs a Vulkan device. With CLONA_TEST_REQUIRE_VULKAN=1 (CI)
// it fails instead, so a missing ICD does not silently skip the whole suite.
#define CLONA_SKIP_WITHOUT_VULKAN(message)                                                                             \
	do                                                                                                                 \
	{                                                                                                                  \
		if (qEnvironmentVariableIntValue("CLONA_TEST_REQUIRE_VULKAN") != 0) QFAIL(message);                            \
		QSKIP(message);                                                                                                \
	} while (false)

namespace clona::test_helpers
{

struct CmsProfileDeleter
{
	void operator()(cmsHPROFILE p) const noexcept
	{
		if (p) cmsCloseProfile(p);
	}
};

struct CmsTransformDeleter
{
	void operator()(cmsHTRANSFORM t) const noexcept
	{
		if (t) cmsDeleteTransform(t);
	}
};

struct CmsToneCurveDeleter
{
	void operator()(cmsToneCurve * c) const noexcept
	{
		if (c) cmsFreeToneCurve(c);
	}
};

using UniqueProfile = std::unique_ptr<void, CmsProfileDeleter>;
using UniqueTransform = std::unique_ptr<void, CmsTransformDeleter>;
using UniqueToneCurve = std::unique_ptr<cmsToneCurve, CmsToneCurveDeleter>;

struct ScopedGpuTex
{
	VulkanRenderer & r;
	GpuTexture tex;
	~ScopedGpuTex() { r.destroyTexture(tex); }
};

inline std::vector<uint8_t> createDisplayP3Icc()
{
	constexpr cmsCIExyY kD65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE kP3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
	constexpr cmsFloat64Number kSrgbParams[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	UniqueToneCurve trc(cmsBuildParametricToneCurve(nullptr, 4, kSrgbParams));
	cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
	UniqueProfile prof(cmsCreateRGBProfile(&kD65, &kP3, curves));
	cmsUInt32Number sz = 0;
	if (!prof || !cmsSaveProfileToMem(prof.get(), nullptr, &sz) || sz == 0) return {};
	std::vector<uint8_t> out(sz);
	if (!cmsSaveProfileToMem(prof.get(), out.data(), &sz)) return {};
	out.resize(sz);
	return out;
}

inline std::array<float, 4> readFp16Pixel(const ImageBuffer & buf, int x, int y)
{
	const auto * px = reinterpret_cast<const qfloat16 *>(buf.constScanLine(y) + static_cast<size_t>(x) * 8);
	std::array<float, 4> out{};
	qFloatFromFloat16(out.data(), px, 4);
	return out;
}

inline bool writeBytesFile(const QString & path, std::span<const uint8_t> data)
{
	QFile f(path);
	if (!f.open(QIODevice::WriteOnly)) return false;
	return f.write(reinterpret_cast<const char *>(data.data()), static_cast<qint64>(data.size())) ==
	       static_cast<qint64>(data.size());
}

} // namespace clona::test_helpers
