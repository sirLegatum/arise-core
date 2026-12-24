#pragma once
// The world's water as the game places it: design/water-volumes.json (tools/pak --water, tools/pak/Water.cs;
// docs/navmesh.md "Water", docs/fishing.md "Where you can fish").
//
// SEEN in the client's paks (CL439850): Verra's water is AoC's own actors. Every sea, lake and river has WaterPPV_C
// actors (native class GameSystemsPlugin.WaterVolume, AWaterVolume) laid along it by PCG, 5,204 of them; each one's
// SwimmingVolume box is where a body swims, its top the water's surface, and 4,313 of them name a fishing interaction
// (FishingDataId, a Fish_<region>_<Lakes|Rivers>_T1 of design/fishing.json). Two AntiWaterVolume boxes take swimming
// out again. The 563 boxes whose top lies at the sea tiles' height (3800) are the sea.
//
// What this answers is where water is near a point: the nearest point, seen from above, that lies in a swim or sea
// box's footprint, outside every anti box at its surface, with its surface within a window round the asker's feet,
// and -- when the caller can say where the ground is -- with the ground there under that surface (a box's corner over
// a bank is not water). Pure: no GameServer, no landscape of its own; the caller hands it the ground.
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace aoc::world {

/// One box of design/water-volumes.json: a swim volume, the sea's, or an anti volume.
struct WaterBox {
    enum class Kind : uint8_t { Swim, Sea, Anti };
    Kind kind = Kind::Swim;
    std::array<double, 3> center{};
    std::array<std::array<double, 3>, 3> axes{};   // the box's own x, y, z in the world, scale included
    std::array<double, 3> extent{};                // half its size along each axis, in its own units
    uint64_t fishing_id = 0;                       // its FishingDataId (0: none saved)
    bool inland_body = false;                      // owner is a lake/river actor (BP_WaterLake/Spline, BP_ProcLake/Spline)
    double min_x = 0, min_y = 0, max_x = 0, max_y = 0;   // the box's bounds seen from above

    /// A point in the box's own frame, in units of its extent along each axis (|u|, |v|, |w| <= 1 inside).
    std::array<double, 3> local(double x, double y, double z) const;
    bool contains(double x, double y, double z) const;
    /// The height of the box's top face over (x, y); none for a box on its side.
    std::optional<double> top_at(double x, double y) const;
    /// Whether (x, y) lies under the box's top face, within its footprint.
    bool covers(double x, double y) const;
};

/// How far from the asker's feet a water surface still counts: no more than `below_cm` under them, no more than
/// `above_cm` over them (config/fishing.json water_below_feet_cm / water_above_feet_cm; docs/fishing.md "Where you can
/// fish" says where the two numbers come from).
struct WaterWindow {
    double below_cm = 1000.0;
    double above_cm = 150.0;
};

/// Axis-aligned 2D world bounds (cm), e.g. the outer extent of open-ocean sea volumes.
struct WaterBounds2D {
    double min_x = 0.0;
    double max_x = 0.0;
    double min_y = 0.0;
    double max_y = 0.0;
};

/// The ground under a point, where the caller knows it (the landscape's heights, a node town's own landscape).
using WaterGroundAt = std::function<std::optional<double>(double x, double y)>;

struct WaterHit {
    double distance_cm = 0;   // from the asker, seen from above
    double x = 0, y = 0;      // the nearest water point found
    double surface_z = 0;     // its surface
    const WaterBox* box = nullptr;
};

/// How far the water within a reach got along the rule's tests, when it found none (`WaterVolumes::why_no_water`), and
/// at the nearest point that got that far: the test that refused it. In the order the tests are asked.
struct WaterMiss {
    enum class Test : uint8_t {
        NoBox,    // no swim or sea box's footprint within the reach
        Window,   // a box, its surface outside the window round the feet
        Anti,     // a box in the window, an anti volume taking it out
        Ground,   // a box in the window, the ground at or over its surface
    };
    Test test = Test::NoBox;
    double distance_cm = 0;   // from the asker, seen from above (all but NoBox, as the next three)
    double x = 0, y = 0;      // the point
    double surface_z = 0;     // its box's surface
    double ground_z = 0;      // Ground: the ground there
    const WaterBox* box = nullptr;
};

/// The spacing of the points `WaterVolumes::nearest` asks: anything 25 cm across is found, and a 15 m reach is some
/// 11,300 points. Chosen.
inline constexpr double kWaterSearchStepCm = 25.0;
/// The most points one `nearest` asks; a wider reach is asked at a coarser spacing.
inline constexpr size_t kWaterSearchMostPoints = 40000;

class WaterVolumes {
public:
    /// design/water-volumes.json's document ("format": "aoc-water/1"). Throws std::runtime_error on anything else,
    /// a box without a finite centre, axes or a positive extent, or none at all.
    static WaterVolumes parse(const nlohmann::json& document);
    /// The file; throws std::runtime_error when it is missing or not understood.
    static WaterVolumes load(const std::filesystem::path& path);

    bool empty() const { return boxes_.empty(); }
    size_t size() const { return boxes_.size(); }
    size_t count(WaterBox::Kind kind) const;
    const std::vector<WaterBox>& boxes() const { return boxes_; }
    /// The sea's surface (sea_surface_z), when the file says.
    std::optional<double> sea_surface_z() const { return sea_surface_z_; }
    /// Axis-aligned 2D bounding box across all ownerless open-ocean sea boxes (`Kind::Sea && !inland_body`).
    std::optional<WaterBounds2D> open_ocean_bounds() const;

    /// The water surface at (x, y), if water lies there for feet at `feet_z`: in a swim or sea box's footprint, its
    /// top within `window` of the feet, in no anti box at that surface, and `ground` (when given and it answers)
    /// under the surface. Of several, the one nearest the feet.
    std::optional<WaterHit> surface_at(double x, double y, double feet_z, const WaterWindow& window,
                                       const WaterGroundAt* ground = nullptr) const;
    /// Highest valid surface of `kind` at (x, y) outside anti boxes and above `ground` (when given);
    /// ignores boxes of other kinds (e.g., an underlying Sea tile beneath a coastal Swim lake).
    std::optional<WaterHit> topmost_surface_at(double x, double y, WaterBox::Kind kind,
                                               const WaterGroundAt* ground = nullptr) const;
    /// Whether (x, y, z) lies in open ocean: inside an ownerless sea box (`Kind::Sea && !inland_body`) whose top
    /// face falls within `window` of `z` — i.e., `z - window.below_cm <= top <= z + window.above_cm`, so
    /// `window.below_cm` caps how far above the sea surface `z` may be and `window.above_cm` caps how deep below
    /// the sea surface `z` may be — with no overlapping inland lake/river body (`inland_body`) in `window` at
    /// that point, outside every anti volume at that surface, and with `ground` (when given and it answers)
    /// strictly below the surface.
    bool open_ocean_at(double x, double y, double z, const WaterWindow& window,
                       const WaterGroundAt* ground = nullptr) const;
    /// The nearest point within `reach_cm` of (x, y), seen from above, where `surface_at` finds water, asked every
    /// `step_cm` (coarser when the reach would ask more than kWaterSearchMostPoints). None when there is none, or the
    /// numbers are not finite, the reach is negative or the step not positive.
    std::optional<WaterHit> nearest(double x, double y, double feet_z, double reach_cm, const WaterWindow& window,
                                    const WaterGroundAt* ground = nullptr, double step_cm = kWaterSearchStepCm) const;
    /// Why `nearest`, asked the same, found none: the same points and the same tests, the test the water got furthest
    /// before and the nearest point it got that far at. Not for a reach that has water, where a point passing every
    /// test is passed over.
    WaterMiss why_no_water(double x, double y, double feet_z, double reach_cm, const WaterWindow& window,
                           const WaterGroundAt* ground = nullptr, double step_cm = kWaterSearchStepCm) const;

private:
    void index();
    void candidates(double x0, double y0, double x1, double y1, std::vector<uint32_t>& out) const;
    std::optional<WaterHit> surface_among(const std::vector<uint32_t>& nearby, double x, double y, double feet_z,
                                          const WaterWindow& window, const WaterGroundAt* ground) const;

    std::vector<WaterBox> boxes_;
    std::vector<uint32_t> anti_;
    std::optional<double> sea_surface_z_;
    // A grid over the boxes' footprints seen from above; a box wider than kWideCells cells is asked always.
    std::unordered_map<uint64_t, std::vector<uint32_t>> cells_;
    std::vector<uint32_t> wide_;
};

}  // namespace aoc::world
