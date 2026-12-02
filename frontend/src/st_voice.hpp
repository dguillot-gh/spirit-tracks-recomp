// Fan voice acting for the cutscenes: when a text box starts showing a line that has a recording, the recording plays
// over the game's sound (the music ducked meanwhile).
//
// The lines are recognised from the letters the game draws (st_text_draw_char sees each one), not from the game's
// message IDs: nothing about the message system needs to be known, and it works with any ROM language whose text the
// index was made from. `<data dir>/voice/index.txt` (tools/voice_pack.py) lists each recorded line:
//   <clip id> TAB <letters needed> TAB <the line's text, without spaces; U+0001 where the player's name goes>
// and `<data dir>/voice/<clip id>.wav` its recording (16-bit PCM, any rate, mono or stereo). A line starts playing once
// the letters drawn in a box so far can only be that line among all of the game's text (<letters needed>, worked out
// by the tool against every message of the ROM); the next line replaces it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace st::voice {

// Reads the index in `dir` (no index: voices stay off). Returns the number of lines found.
int init(const std::filesystem::path& dir);
bool enabled();
// Whether a line is playing.
bool speaking();
// Letters drawn so far in any text box (on_char): a count that stops while the text waits for the player.
uint64_t letters_drawn();

// Mixes the playing line into the game's 48 kHz stereo samples (in place), ducking them while it plays.
void mix(int16_t* samples, size_t frames);
// The game's sound was not played (fast forward, a hitch): the line moves on as if it had been.
void skip(size_t frames);

// Stops the line and forgets the boxes' text (a save state was loaded).
void reset();

// From st_text.cpp's hooks: a letter drawn on canvas `canvas`, and a canvas emptied.
void on_char(uint32_t canvas, uint16_t codepoint);
void on_clear(uint32_t canvas);

}  // namespace st::voice
