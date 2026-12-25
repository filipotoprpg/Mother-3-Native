#pragma once
// mother3_credits_view.h -- the ending's cast roll and staff roll in the
// widescreen output (round 40; the user).
//
// Room 271 shows the cast (OBJ only: the members and their names rise at
// 0.25 px a frame over black) and then the staff roll (BG0: a 256x512 text
// map scrolled 1 px every 4 frames; BG3 pictures in a window, fixed). Room
// 268 is the closing "FIM" picture. The camera clamp put the native picture
// at x 32 (the room map's left edge); both rolls only showed between the
// native picture's rows.
//
//   Cast: the native picture at the output's bottom (centred across). A name
//   is created by the game at the native bottom row (y 159) and removed near
//   the top (y ~3); members are culled once above the picture. So nothing has
//   to be invented below the picture: everything enters at the output's
//   bottom as natively at the screen's. The members are the game's room
//   objects (0x0200C3C8): the game stops drawing one once its feet pass the
//   native top (or a side), but its object goes on rising with the roll until
//   far above the output. So a member the game does not draw is drawn whole
//   at its object's own place, from the ROM pictures of its animation, which
//   goes on (the game holds the counter of what it does not draw). (Round 42;
//   before, each sprite of a member rose on its own at a pace measured from
//   16 frames: heads sank into bodies on the way up.) A name the game removes
//   at the top rises on with the roll. The columns beside the native picture
//   are bars of the backdrop's colour: many members wait or stop right beside
//   it, out of the game's sight (the user); they come and go at the bars'
//   edges as natively at the screen's.
//   Staff: centred; BG0's text continues into the margins above and below
//   (the 512-row map holds the lines that went out and the next ones),
//   inside the native columns; the margins are the backdrop colour.
//   FIM: centred.
//
// MOTHER3_WS_CREDITS=0: off (the field camera clamp, as before).

#include "mother3_extended_view.h"
#include "mother3_object_view.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mother3 {

class CreditsView {
public:
    enum class Phase { None, Cast, Staff, Fim };
    // Frame start: the phase, the placement and this frame's margin picture.
    // frame: the guest frame number (a gap: pictures were left out).
    void prepare(const ViewMemory& m, int width, int height, unsigned long long frame);
    void reset();
    Phase phase() const { return phase_; }
    // The native picture's place for this frame (false: not a credits frame).
    bool placement(int* left, int* top) const;
    // The finished output (engine g_ws_frame_post_provider).
    void paint(std::uint8_t* rgb, std::size_t stride, int width, int height, int left, int top) const;

private:
    struct Entry {
        unsigned tile = 0, pal = 0, shape = 0, size = 0;
        bool hf = false, vf = false;
        int x = 0, y = 0, prio = 0, oam = 0;        // native-relative; in a pose: from the member's feet
        std::vector<std::uint8_t> tiles;            // 4bpp, 1D, 32 bytes each
        std::array<std::uint16_t, 16> colours{};
        // a name: its last rows with the roll's position then
        std::vector<std::pair<long long, int>> path;
    };
    // A name the game removed on its way out through the top.
    struct Copy {
        Entry e;
        long long c16 = 0;   // its row in 1/16 px = the roll's position + c16
    };
    // What the game has in one room object.
    struct Object {
        bool ok = false;
        bool hold = false;       // its animation stops at the last picture
        int x16 = 0, y16 = 0;    // feet, native-relative, 1/16 px
        int half = 0;            // half its width
        unsigned sprite = 0, tile0 = 0, tiles = 0, pal = 0, anim = 0, counter = 0;
        int speed = 0;           // of the animation, counts a frame
        int shadow = 0;          // its template: 0 none, 1 or 2
        std::uint32_t record = 0, sheet = 0;   // the picture it is drawn with (0: not drawn)
    };
    using Objects = std::array<Object, 25>;
    // How to draw a member: its animation's ROM pictures and the rest.
    struct Look {
        RomAnim rom;
        unsigned pal = 0, counter = 0;
        int speed = 0, shadow = 0, order = 127;
        bool hold = false;
        std::uint32_t record = 0, sheet = 0;   // the game's own choice; 0: by the counter
    };
    struct Member {
        unsigned sprite = 0;
        unsigned anim = 0xFFFF;
        Look look;
        int x16 = 0, y16 = 0;    // where it was
    };
    Objects read_objects(const ViewMemory& m) const;
    // The sprites of a look (places from the feet).
    std::vector<Entry> pose(const ViewMemory& m, const Look& look) const;
    static void step(Look& look, int frames);
    void render_cast(const ViewMemory& m);
    void clear_cast();
    void render_staff(const ViewMemory& m);
    void put(int x, int y, std::uint16_t bgr);
    void fill_margins(std::uint16_t bd);
    static Entry capture(const ViewMemory& m, int k);

    Phase phase_ = Phase::None;
    int width_ = 0, height_ = 0, left_ = 0, top_ = 0;
    unsigned room_ = 0xFFFF;
    bool staff_seen_ = false;   // this room visit reached the staff roll
    // this frame's margin picture: BGR555 | 0x8000 where painted
    std::vector<std::uint16_t> layer_;
    bool fill_margins_ = false;
    std::uint16_t backdrop_ = 0;
    std::uint16_t fill_ = 0;     // the margins' fill this frame (0x8000 | BGR555)
    // cast roll
    std::vector<Entry> prev_;            // the names of the frame before
    std::vector<Copy> copies_;
    std::array<Member, 25> members_;
    std::array<Objects, 3> objects_;     // now, one frame ago, two frames ago
    std::array<long long, 3> roll16_{};  // the roll's position then
    int known_ = 0;                      // how many of these are of successive frames
    unsigned long long frame_ = 0;
    int elapsed_ = 1;                    // guest frames since the last picture
    int fade_mode_ = 0, fade_evy_ = 0;
    unsigned fade_targets_ = 0;
};

}  // namespace mother3
