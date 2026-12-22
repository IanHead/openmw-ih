// Bakes the tileable relief laid over distant land (files/shaders/vulkan/distantland.glsl).
//
//     g++ -O3 -march=native -o erode erode.cpp && ./erode <heights.f32> [seed [smoothing [scoring [steepness]]]]
//     bake_crags.py <heights.f32> <out.png> [preview.png]
//
// Land that rises steadily while streams cut into it (the stream power law, solved
// implicitly as by Braun and Willett, 2013), on a square that wraps around. It
// grows ridges, gullies and valley floors, which no sum of noise does.
// Writes SIZE x SIZE floats, row by row.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <queue>
#include <random>
#include <vector>

constexpr int Size = 1024;
constexpr int Count = Size * Size;
using Field = std::vector<float>;

static int at(int x, int y)
{
    return ((y + Size) % Size) * Size + (x + Size) % Size;
}

// Periodic gradient noise with `period` cells across the square.
struct Noise
{
    int mPeriod;
    std::vector<float> mX, mY;
    Noise(int period, std::mt19937& rng)
        : mPeriod(period)
        , mX(period * period)
        , mY(period * period)
    {
        std::uniform_real_distribution<float> angle(0.f, 6.2831853f);
        for (int i = 0; i < period * period; ++i)
        {
            const float a = angle(rng);
            mX[i] = std::cos(a);
            mY[i] = std::sin(a);
        }
    }
    float operator()(float x, float y) const
    {
        x *= mPeriod;
        y *= mPeriod;
        const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
        const float fx = x - ix, fy = y - iy;
        const auto corner = [&](int i, int j) {
            const int cx = ((ix + i) % mPeriod + mPeriod) % mPeriod, cy = ((iy + j) % mPeriod + mPeriod) % mPeriod;
            return mX[cy * mPeriod + cx] * (fx - i) + mY[cy * mPeriod + cx] * (fy - j);
        };
        const auto ease = [](float t) { return t * t * t * (t * (t * 6 - 15) + 10); };
        const float u = ease(fx), v = ease(fy);
        return 1.5f
            * ((corner(0, 0) * (1 - u) + corner(1, 0) * u) * (1 - v) + (corner(0, 1) * (1 - u) + corner(1, 1) * u) * v);
    }
};

int main(int argc, char** argv)
{
    std::mt19937 rng(argc > 2 ? std::atoi(argv[2]) : 1307);
    std::uniform_real_distribution<float> unit(0.f, 1.f);
    Field height(Count), uplift(Count), hardness(Count);
    std::vector<char> outlet(Count);
    {
        const Noise bendX(3, rng), bendY(3, rng), bend2X(8, rng), bend2Y(8, rng);
        const Noise valley(3, rng), valley2(7, rng), lift(4, rng), hard(9, rng), hard2(31, rng);
        for (int y = 0; y < Size; ++y)
            for (int x = 0; x < Size; ++x)
            {
                float u = (x + .5f) / Size, v = (y + .5f) / Size;
                const float du = .09f * bendX(u, v) + .03f * bend2X(u, v), dv = .09f * bendY(u, v) + .03f * bend2Y(u, v);
                u += du;
                v += dv;
                const int i = at(x, y);
                // Valley floors wind along the zero lines of a noise: the streams end there.
                outlet[i] = std::abs(valley(u, v) + .35f * valley2(u, v)) < .008f && lift(v, u) > -.1f;
                uplift[i] = 1.f + .8f * lift(u, v);
                hardness[i] = std::exp(.7f * hard(u, v) + .5f * hard2(u, v));
                height[i] = outlet[i] ? 0.f : unit(rng) * .5f;
            }
    }

    constexpr int Dx[8] = { 1, -1, 0, 0, 1, 1, -1, -1 }, Dy[8] = { 0, 0, 1, -1, 1, -1, 1, -1 };
    constexpr float Diagonal = 1.41421356f;
    constexpr int Steps = 260;
    // Creep, which sets how broad the faces between the gullies grow, and the
    // last steps, which go with little of it and score those faces.
    const int smoothing = argc > 3 ? std::atoi(argv[3]) : 40;
    const int scoring = argc > 4 ? std::atoi(argv[4]) : 12;
    const float talus = argc > 5 ? std::atof(argv[5]) : 1.4f;
    std::vector<int> order(Count), receiver(Count);
    std::vector<float> distance(Count), area(Count), filled(Count);
    std::vector<char> seen(Count);
    using Entry = std::pair<float, int>;
    for (int step = 0; step < Steps; ++step)
    {
        // Flood from the outlets: every place gets a way down, out of hollows too.
        std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
        std::fill(seen.begin(), seen.end(), 0);
        for (int i = 0; i < Count; ++i)
            if (outlet[i])
            {
                filled[i] = height[i];
                seen[i] = 1;
                open.push({ filled[i], i });
            }
        int n = 0;
        while (!open.empty())
        {
            const int i = open.top().second;
            open.pop();
            order[n++] = i;
            for (int k = 0; k < 8; ++k)
            {
                const int j = at(i % Size + Dx[k], i / Size + Dy[k]);
                if (seen[j])
                    continue;
                seen[j] = 1;
                filled[j] = std::max(height[j], filled[i] + 1e-4f);
                open.push({ filled[j], j });
            }
        }
        // Streams pick among the ways down by steepness, so that they don't
        // keep to the eight directions of the grid.
        for (int i = 0; i < Count; ++i)
        {
            area[i] = 1;
            receiver[i] = i;
            if (outlet[i])
                continue;
            float best = -1;
            for (int k = 0; k < 8; ++k)
            {
                const int j = at(i % Size + Dx[k], i / Size + Dy[k]);
                const float d = k < 4 ? 1.f : Diagonal;
                const float slope = (filled[i] - filled[j]) / d;
                if (slope <= 0)
                    continue;
                const float score = slope * (.35f + unit(rng));
                if (score > best)
                {
                    best = score;
                    receiver[i] = j;
                    distance[i] = d;
                }
            }
        }
        for (int k = n - 1; k >= 0; --k)
            if (receiver[order[k]] != order[k])
                area[receiver[order[k]]] += area[order[k]];
        for (int k = 0; k < n; ++k)
        {
            const int i = order[k], r = receiver[i];
            if (r == i)
                continue;
            const float cut = .22f * std::pow(area[i], .45f) / hardness[i] / distance[i];
            const float raised = height[i] + uplift[i];
            height[i] = raised > height[r] ? (raised + cut * height[r]) / (1 + cut) : raised;
            // Slopes steeper than rock can stand fall in.
            height[i] = std::min(height[i], height[r] + talus * hardness[i] * distance[i]);
        }
        // Creep rounds what is loose.
        const bool last = step >= Steps - scoring;
        for (int pass = 0; pass < (last ? 1 : smoothing); ++pass)
        {
            Field next = height;
            for (int y = 0; y < Size; ++y)
                for (int x = 0; x < Size; ++x)
                {
                    const int i = at(x, y);
                    if (!outlet[i])
                        next[i] += (last ? .05f : .2f)
                            * (height[at(x + 1, y)] + height[at(x - 1, y)] + height[at(x, y + 1)]
                                + height[at(x, y - 1)] - 4 * height[i]);
                }
            height.swap(next);
        }
    }
    FILE* file = std::fopen(argv[1], "wb");
    if (!file || std::fwrite(height.data(), sizeof(float), Count, file) != Count)
        return 1;
    return std::fclose(file);
}
