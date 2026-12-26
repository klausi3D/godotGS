#ifndef GAUSSIAN_DC_DISPLAY_H
#define GAUSSIAN_DC_DISPLAY_H

#include "gaussian_data.h"

#include <cmath>

// The visible colour of a DC coefficient and back (docs/architecture/adr-splat-colour-encoding.md), as the shader decodes it
// (evaluate_sh_with_bands(), gs_sh_binning.glsl): LINEAR_RGB is x + 0.5, LEGACY_BIAS is 1.5 * sigmoid(x) - 0.25. A splat without
// a tag has the bit of LEGACY_BIAS and is shown as such, so it is converted as such here too.
inline double gaussian_dc_to_display(double p_dc, GaussianDCEncoding p_encoding) {
	return p_encoding == GAUSSIAN_DC_ENCODING_LINEAR_RGB ? p_dc + 0.5 : 1.5 / (1.0 + std::exp(-p_dc)) - 0.25;
}

// LEGACY_BIAS can only show colours between -0.25 and 1.25, both excluded. Others become the nearest one within 0.00015 of them.
inline double gaussian_display_to_dc(double p_display, GaussianDCEncoding p_encoding) {
	if (p_encoding == GAUSSIAN_DC_ENCODING_LINEAR_RGB) {
		return p_display - 0.5;
	}
	const double share = CLAMP((p_display + 0.25) / 1.5, 1.0e-4, 1.0 - 1.0e-4);
	return std::log(share / (1.0 - share));
}

// Alpha is no coefficient and stays as it is.
inline Color gaussian_dc_to_display(const Color &p_dc, GaussianDCEncoding p_encoding) {
	return Color(float(gaussian_dc_to_display(double(p_dc.r), p_encoding)), float(gaussian_dc_to_display(double(p_dc.g), p_encoding)),
			float(gaussian_dc_to_display(double(p_dc.b), p_encoding)), p_dc.a);
}
inline Color gaussian_display_to_dc(const Color &p_display, GaussianDCEncoding p_encoding) {
	return Color(float(gaussian_display_to_dc(double(p_display.r), p_encoding)), float(gaussian_display_to_dc(double(p_display.g), p_encoding)),
			float(gaussian_display_to_dc(double(p_display.b), p_encoding)), p_display.a);
}

#endif // GAUSSIAN_DC_DISPLAY_H
