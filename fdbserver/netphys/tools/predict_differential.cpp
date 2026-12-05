// predict_differential -- the integer position predictor of netphys_motion_sample.h against its Lean spec.
//
// The header ports contract-entity-packet EntityPacket/Predict.lean dispWith to C99 for the world guest,
// netphysd and the page's gates. predict_golden.csv beside this file is the spec's emitted vectors, copied
// byte for byte from V-Sekai-fire/contract-entity-packet at dde2215a95cbf9937e7ea303c60048140288e361 (the
// file last changed in 851d9f46922e). Every displacement must match exactly; the same kernel with floor
// division in its last step, a planted rounding, must miss some, or the vectors do not test the rounding.
//
//   predict_differential <predict_golden.csv>
#include "fdbserver/netphys/netphys_motion_sample.h"

#include <cstdio>
#include <fstream>
#include <string>

namespace {

netphys_wide floorDivide(netphys_wide p_numerator, netphys_wide p_denominator) {
	netphys_wide quotient = p_numerator / p_denominator;
	return (p_numerator % p_denominator != 0 && p_numerator < 0) ? quotient - 1 : quotient;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 2) {
		std::printf("usage: predict_differential <predict_golden.csv>\n");
		return 2;
	}
	std::ifstream vectors(argv[1]);
	std::string line;
	if (!std::getline(vectors, line) || line != "vpp,vp,vf,vt,lag,vmax_um_per_tick,disp_um") {
		std::printf("predict_differential: %s is not Predict.lean's vector file\n", argv[1]);
		return 2;
	}
	size_t rows = 0, mismatches = 0, plantedMisses = 0;
	while (std::getline(vectors, line)) {
		long long beforePrevious, previous, from, to, lag, fullScale, displacement;
		if (std::sscanf(line.c_str(),
		                "%lld,%lld,%lld,%lld,%lld,%lld,%lld",
		                &beforePrevious,
		                &previous,
		                &from,
		                &to,
		                &lag,
		                &fullScale,
		                &displacement) != 7) {
			std::printf("predict_differential: unreadable row %zu: %s\n", rows + 1, line.c_str());
			return 2;
		}
		rows++;
		int64_t ported = netphys_predict_displacement_with(
		    netphys_rounded_divide, beforePrevious, previous, from, to, lag, fullScale);
		int64_t planted =
		    netphys_predict_displacement_with(floorDivide, beforePrevious, previous, from, to, lag, fullScale);
		if (ported != displacement) {
			mismatches++;
			if (mismatches <= 5) {
				std::printf("  row %zu: %s -> %lld\n", rows, line.c_str(), (long long)ported);
			}
		}
		plantedMisses += planted != displacement ? 1 : 0;
	}
	bool pass = rows > 0 && mismatches == 0 && plantedMisses > 0;
	std::printf("PREDICT DIFFERENTIAL (netphys_motion_sample.h against Predict.lean's emitted vectors)\n");
	std::printf(
	    "  %zu vectors, %zu mismatches -> %s\n", rows, mismatches, mismatches == 0 ? "byte for byte" : "DIFFERS");
	std::printf("  planted floor division in the last step: %zu of %zu vectors missed -> %s\n",
	            plantedMisses,
	            rows,
	            plantedMisses > 0 ? "caught" : "NOT CAUGHT");
	std::printf("  RESULT: %s\n", pass ? "the C99 predictor is the Lean spec's" : "FAIL");
	return pass ? 0 : 1;
}
