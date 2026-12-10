#pragma once

// Free of plugin headers (no PCH, globals or CommonLib) so a console driver can run SelfTest() with `cl /std:c++20`.

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_set>

namespace FluidFieldSim::SeaWater
{
	/**
	 * @brief Why a water plane is or is not the sea. The sim does not run on the sea; everything else is in.
	 *
	 * The sea is the worldspace's default water: its default water height (DNAM) with the sea's water form. Sea forms are the
	 * worldspace's water (NAM2) plus the water type of every loaded exterior cell whose cell water sits at that height (the
	 * engine's ocean, XCWT overrides included). Cell water at that height is the sea whatever its form. A placed plane at that
	 * height is the sea only with a sea form, so river meshes (river mouths) and lakes with their own water type stay in.
	 * No flowmap is read.
	 */
	enum class Reason : uint8_t
	{
		NoWorldSpace,  ///< Interior: no sea
		OffSeaLevel,   ///< Not at the worldspace's default water height
		SeaCell,       ///< Cell water at the default height: the ocean
		SeaForm,       ///< Placed plane at the default height with a sea water form
		OwnForm        ///< Placed plane at the default height with its own water form (river mouth, sea-level lake)
	};

	/** @brief How far from the default water height a plane still counts as at sea level. */
	inline constexpr float SEA_LEVEL_TOLERANCE = 1.0f;

	constexpr bool IsSea(Reason a_reason) { return a_reason == Reason::SeaCell || a_reason == Reason::SeaForm; }

	inline const char* Name(Reason a_reason)
	{
		switch (a_reason) {
		case Reason::NoWorldSpace:
			return "no worldspace";
		case Reason::OffSeaLevel:
			return "off sea level";
		case Reason::SeaCell:
			return "SEA cell water at sea level";
		case Reason::SeaForm:
			return "SEA sea form at sea level";
		default:
			return "own form at sea level";
		}
	}

	/**
	 * @brief Classifies one water plane.
	 * @param a_seaLevel The worldspace's default water height; NaN without a worldspace.
	 * @param a_seaForms Sea water form IDs (see Reason).
	 * @param a_cellWater True for a cell's own water, false for a water object's bound.
	 */
	inline Reason Classify(float a_seaLevel, const std::unordered_set<uint32_t>& a_seaForms, float a_height, uint32_t a_formID, bool a_cellWater)
	{
		if (std::isnan(a_seaLevel))
			return Reason::NoWorldSpace;
		if (!(std::abs(a_height - a_seaLevel) <= SEA_LEVEL_TOLERANCE))
			return Reason::OffSeaLevel;
		if (a_cellWater)
			return Reason::SeaCell;
		return a_seaForms.contains(a_formID) ? Reason::SeaForm : Reason::OwnForm;
	}

	/** @brief Synthetic planes for each case the rule must handle; appends PASS/FAIL lines. */
	inline bool SelfTest(std::string& a_report)
	{
		bool pass = true;
		const auto check = [&](bool a_ok, const char* a_what) {
			a_report += a_ok ? "    PASS " : "    FAIL ";
			a_report += a_what;
			a_report += '\n';
			pass = pass && a_ok;
		};
		constexpr float sea = -14000.0f;
		constexpr uint32_t worldWater = 0x18, coastCellWater = 0x100, river = 0x200, lake = 0x300;
		const std::unordered_set<uint32_t> seaForms{ worldWater, coastCellWater };
		const float noWorld = std::numeric_limits<float>::quiet_NaN();

		check(Classify(sea, seaForms, sea, worldWater, true) == Reason::SeaCell, "open sea: cell water at sea level is out");
		check(Classify(sea, seaForms, sea + 0.4f, coastCellWater, true) == Reason::SeaCell, "open sea: XCWT cell water at sea level is out");
		check(Classify(sea, seaForms, sea, worldWater, false) == Reason::SeaForm, "open sea: placed plane of the world's water at sea level is out");
		check(Classify(sea, seaForms, sea, coastCellWater, false) == Reason::SeaForm, "open sea: placed plane of a sea cell's water type is out");
		check(Classify(sea, seaForms, sea, river, false) == Reason::OwnForm, "Solitude river mouth: river mesh at sea level is in");
		check(Classify(sea, seaForms, sea + 0.9f, lake, false) == Reason::OwnForm, "sea-level lake with its own water type is in");
		check(Classify(sea, seaForms, sea, worldWater, false) == Reason::SeaForm, "coastal lagoon in the sea's water is out");
		check(Classify(sea, seaForms, sea, lake, false) == Reason::OwnForm, "coastal lagoon with its own water type is in");
		check(Classify(sea, seaForms, sea + 300.0f, worldWater, false) == Reason::OffSeaLevel, "lake above sea level in the world's water is in");
		check(Classify(sea, seaForms, sea + 300.0f, 0, true) == Reason::OffSeaLevel, "cell water above sea level is in");
		check(Classify(sea, seaForms, sea - 1.5f, worldWater, false) == Reason::OffSeaLevel, "1.5 units off sea level is in");
		check(Classify(noWorld, seaForms, sea, worldWater, true) == Reason::NoWorldSpace, "interior cell water is in");
		check(Classify(noWorld, seaForms, sea, worldWater, false) == Reason::NoWorldSpace, "interior plane is in");
		for (const auto reason : { Reason::NoWorldSpace, Reason::OffSeaLevel, Reason::OwnForm })
			check(!IsSea(reason), "only SeaCell and SeaForm leave the sim");
		return pass;
	}
}
