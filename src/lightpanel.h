#pragma once
// Light: one slim panel for the light and colour of a picture or a clip. Ready-made looks drawn from the picture itself, what
// the picture holds as a graph that can be pulled, and the few sliders people use. It's handed a grade and a small copy of the
// picture, gives back what a hand did, and knows nothing of the window it's in.
#include <windows.h>
#include <d2d1_1.h>

#include <cstdint>
#include <string>
#include <vector>

#include "grade.h"
#include "theme.h"
#include "ui.h"

class LightPanel {
public:
    enum Did { kNothing, kRest, kStepped, kMoved, kSet }; // let go where it began; by a key, more may follow; a hand is still on it; worth an undo step
    static constexpr float kWide = 292;
    static constexpr double kFew = 64000; // pixels of a picture that are counted and tried things on: hand Of a copy of at least that many

    explicit LightPanel(const wchar_t* lastKey); // the setting the last picture's light is kept in

    void Of(const grade::Pixels& pic, const grade::Box& part); // the picture, or a copy of it, and which part of that is kept. nothing is done when they're the same as before
    static float Tall(float room); // how high it is where there's that much
    Did Draw(Ui& ui, const Theme& t, const D2D1_RECT_F& r, grade::Grade& g); // g is changed in place
    int Losing() const { return losing; } // alt is down on a slider: show what's lost at the bright end (1) or the dark (2)

    bool Typing() const { return typing >= 0; } // a number: the window hands its keys here
    void Key(WPARAM key); // a key while typing
    void Char(wchar_t c);
    void Finish(bool keep); // the number goes in with the next Draw

    void Drop(); // what's on the card, before it goes
    static void Remember(const wchar_t* lastKey, const grade::Grade& g); // the next picture is offered the same

    // exposure, contrast, highlights and shadows set to suit. the middle of what isn't pure white or black comes to between
    // kAutoLow and kAutoHigh, unless that would clip more than kAutoLoss of it or grey the white of a page
    static grade::Grade Auto(const grade::Pixels& copy, const grade::Base& around, grade::Grade g);
    static constexpr float kAutoLow = 0.36f, kAutoHigh = 0.58f, kAutoLoss = 0.005f;

private:
    static constexpr int kLooks = 6, kLast = kLooks + 1, kMine = kLooks + 2, kTiles = kLooks + 3; // the first is the picture as it came
    static constexpr int kBins = 64;
    struct Tile {
        grade::Grade how;
        bool there = false;
        std::vector<uint8_t> px;
        ComPtr<ID2D1Bitmap> bmp;
        ComPtr<ID2D1BitmapBrush> brush;
    };

    grade::Pixels Few() const;
    void Bake(Tile& k) const;
    Did Looks(Ui& ui, const Theme& t, const D2D1_RECT_F& r, grade::Grade& g);
    void Picture(Ui& ui, Tile& k, const D2D1_RECT_F& r, float radius);
    Did Graph(Ui& ui, const Theme& t, const D2D1_RECT_F& r, grade::Grade& g);
    void Count(const grade::Grade& g);
    Did Slide(Ui& ui, const Theme& t, int row, const D2D1_RECT_F& r, grade::Grade& g);
    void Number(Ui& ui, const Theme& t, int row, const D2D1_RECT_F& r, float v);
    void Hint(Ui& ui, const D2D1_RECT_F& r, const std::wstring& words);
    void DrawHint(Ui& ui, const Theme& t, const D2D1_RECT_F& in);

    std::vector<uint8_t> few; // the kept part, small
    uint32_t fewW = 0, fewH = 0;
    grade::Base base;
    const uint8_t* ofPx = nullptr; // what that was made from
    grade::Box ofPart;
    Tile tiles[kTiles];

    std::vector<uint32_t> bins; // red, green, blue
    ComPtr<ID2D1PathGeometry> hills[3];
    D2D1_RECT_F hillsAt{};
    grade::Grade counted;
    double countedAt = 0;
    bool fresh = true; // nothing counted yet

    grade::Grade began; // as it was when the hand came down
    float grip = 0; // how far off the thumb's middle it's held
    int tapped = -1; // the slider pressed last, and when: twice puts it back
    double tappedAt = 0;
    bool put = false; // it was, and the hand is still down
    int losing = 0;

    int typing = -1;
    std::wstring typed;
    bool whole = false; // the number is picked whole: the first key replaces it
    int giveRow = -1; // what was typed, for the next Draw
    float giveTo = 0;
    D2D1_RECT_F typeAt{};

    std::wstring hintNow, hintWas, hintText;
    D2D1_RECT_F hintRect{}, hintAt{};
    double hintSince = 0;
};
