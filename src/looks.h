#pragma once
// The ready-made looks, our own: the same on a picture and on a clip. Each is a grade as grade::Load reads it. Only the
// warm and the cool one tint plain white: under the rest a page stays a page.

namespace looks {

struct Look {
    const wchar_t* name;
    const wchar_t* about; // what it does, said when the mouse rests on it
    const char* how;
};
inline constexpr Look kAll[] = {
    {L"Crisp", L"a little more of everything", "grade 1 contrast=0.18 shadows=0.12 vibrance=0.2 clarity=0.28"},
    {L"Amber", L"warm, as late sun", "grade 1 exposure=0.08 contrast=0.1 shadows=0.15 warmth=0.4 vibrance=0.15"},
    {L"Frost", L"cool and clear", "grade 1 contrast=0.12 warmth=-0.36 tint=-0.06 vibrance=0.1 clarity=0.12"},
    {L"Night", L"deep blue shadows", "grade 1 contrast=0.16 shadows=-0.12 vibrance=-0.1 zoneLow=0.61,0.42,0 zoneMid=0.08,0.14,0"},
    {L"Dusty", L"soft and faded", "grade 1 contrast=-0.14 blacks=0.5 vibrance=-0.22 zoneMid=0.1,0.15,0"},
    {L"Ink", L"black and white", "grade 1 contrast=0.24 saturation=-1 clarity=0.2"},
};
inline constexpr int kCount = (int)(sizeof kAll / sizeof *kAll);

}
