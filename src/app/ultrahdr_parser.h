#pragma once

#include <QImage>
#include <QString>

#include <optional>

namespace clona
{

/// ISO 21496-1 / Google Ultra HDR Gain Map metadata extracted from XMP (hdrgm namespace).
struct GainMapParams
{
	float gainMapMin = 0.0f;        ///< log2 minimum gain factor
	float gainMapMax = 0.0f;        ///< log2 maximum gain factor (e.g. +2.32 EV = ~5x peak)
	float gamma = 1.0f;             ///< Gain map encoding gamma
	float offsetSdr = 1.0f / 64.0f; ///< Linear SDR offset before gain multiplication
	float offsetHdr = 1.0f / 64.0f; ///< Linear HDR offset after gain multiplication
	float hdrCapacityMin = 0.0f;    ///< Minimum display headroom (log2) where gain starts
	float hdrCapacityMax = 0.0f;    ///< Maximum display headroom (log2) for full gain
	bool baseIsHdr = false;

	/// Human-readable badge string, e.g. "Ultra HDR (+2.3 EV Gain Map)".
	[[nodiscard]] QString description() const;
};

/// Extracted Ultra HDR Gain Map pixels and ISO 21496-1 reconstruction parameters.
struct UltraHdrData
{
	GainMapParams params;
	QImage gainMap; ///< Grayscale8 gain map oriented identically to the primary SDR image.
};

/// Dedicated parser and linear-light FP16 reconstructor for Google Pixel / ISO 21496-1 Ultra HDR JPEGs.
/// Keeps MPF/GContainer byte extraction, XMP hdrgm parsing, and gain-map math isolated from ImageLoader.
class UltraHdrParser
{
public:
	/// Fast metadata-only probe (reads container/XMP without decoding gain map pixels).
	[[nodiscard]] static std::optional<GainMapParams> probe(const QString & path);

	/// Extracts and decodes the embedded Gain Map JPEG + ISO 21496-1 parameters.
	[[nodiscard]] static std::optional<UltraHdrData> loadGainMap(const QString & path);

	/// Reconstructs an unbounded linear-light FP16 (Format_RGBA16FPx4) HDR image from an 8-bit SDR base
	/// and its Gain Map using precomputed 256-entry EOTF/gain LUTs across parallel CPU threads.
	/// Values > 1.0 represent HDR highlights above SDR diffuse white.
	[[nodiscard]] static QImage reconstructHdrFp16(const QImage & sdrBase, const UltraHdrData & uhdr,
	                                               float hdrHeadroomEv);
};

} // namespace clona
