#include "cloth.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace SceneUtil
{
    namespace
    {
        constexpr float unitsPerMetre = 70.f;
        constexpr float gravity = 9.81f * unitsPerMetre;
        constexpr float turn = 6.2831853f;
        // Stiff cloth of half a kilogram per square metre: how much air that
        // meets it square on speeds it up, per unit of way.
        constexpr float drag = 1.44f / unitsPerMetre;
        constexpr float skin = 0.06f / unitsPerMetre;

        struct Points
        {
            float *mX, *mY, *mZ;
        };

        // Brings N pairs side by side back to their distance; the shares say
        // how much of the way each end goes.
        template <int N>
        void hold(const Points& points, int a, int b, float length, float shareA, float shareB)
        {
            std::array<float, N> x, y, z, off;
            for (int i = 0; i < N; ++i)
            {
                x[i] = points.mX[b + i] - points.mX[a + i];
                y[i] = points.mY[b + i] - points.mY[a + i];
                z[i] = points.mZ[b + i] - points.mZ[a + i];
            }
            for (int i = 0; i < N; ++i)
                off[i] = 1.f - length / std::sqrt(x[i] * x[i] + y[i] * y[i] + z[i] * z[i] + 1e-9f);
            for (int i = 0; i < N; ++i)
            {
                x[i] *= off[i];
                y[i] *= off[i];
                z[i] *= off[i];
            }
            for (int i = 0; i < N; ++i)
            {
                points.mX[a + i] += x[i] * shareA;
                points.mY[a + i] += y[i] * shareA;
                points.mZ[a + i] += z[i] * shareA;
            }
            for (int i = 0; i < N; ++i)
            {
                points.mX[b + i] -= x[i] * shareB;
                points.mY[b + i] -= y[i] * shareB;
                points.mZ[b + i] -= z[i] * shareB;
            }
        }
    }

    void ClothWind::advance(double time, const osg::Vec3d& way, double speed)
    {
        const double passed = mTime < 0 ? 0 : std::clamp(time - mTime, 0.0, 0.25);
        mTime = time;
        mWay = way;
        // Weather changes over seconds.
        mSpeed += (speed - mSpeed) * (mSpeed <= 0 ? 1 : 1 - std::exp(-passed / 1.5));
        // Its pattern is carried along with it. (Repeats after a long while,
        // so that it stays exact.)
        mBlown = std::fmod(mBlown + mSpeed * passed, 5200.0 * 2600 * 11);
    }

    osg::Vec3f ClothWind::gustAt(const osg::Vec3d& place) const
    {
        const osg::Vec3d side(-mWay.y(), mWay.x(), 0);
        const double s = place * mWay - mBlown, q = place * side;
        const auto wave = [&](double length, double phase) { return std::sin(s * (turn / length) + phase); };
        const double gust = 0.5 * wave(2600, 1.3 * std::sin(q * (turn / 3100))) + 0.32 * wave(1130, q / 900)
            + 0.18 * wave(470, 2 + q / 400);
        const double veer = 0.32 * wave(5200, q / 4000) + 0.22 * wave(1700, 1 + q / 1500);
        const double strength = mSpeed * std::max(0.12, 1 + 0.55 * gust);
        return osg::Vec3f((mWay * std::cos(veer) + side * std::sin(veer)) * strength);
    }

    osg::Vec3f ClothWind::at(const osg::Vec3d& place, const osg::Vec3f& gust) const
    {
        const osg::Vec3d side(-mWay.y(), mWay.x(), 0);
        const double s = place * mWay - mBlown, q = place * side, z = place.z();
        const auto wave = [&](double length, double phase) {
            return static_cast<float>(std::sin(s * (turn / length) + phase));
        };
        const float along = 0.6f * wave(187, z / 41 + q / 63) + 0.4f * wave(83, q / 29 - z / 23);
        const float across = 0.6f * wave(229, 1.7 + z / 37 - q / 71) + 0.4f * wave(97, z / 19 + q / 31);
        const float up = 0.6f * wave(163, 4.1 + q / 47 - z / 59) + 0.4f * wave(71, 2.9 - q / 27);
        const float strength = gust.length();
        return gust * (1 + 0.35f * along) + osg::Vec3f(side) * (0.35f * strength * across)
            + osg::Vec3f(0, 0, 0.22f * strength * up);
    }

    std::shared_ptr<const ClothPattern> ClothPattern::read(
        const osg::Geometry& source, const std::vector<osg::Vec3f>& rest, osg::Vec3f down)
    {
        const auto* normals = dynamic_cast<const osg::Vec3Array*>(source.getNormalArray());
        const auto* vertices = dynamic_cast<const osg::Vec3Array*>(source.getVertexArray());
        if (!vertices || rest.size() != vertices->size() || rest.size() < 4 || rest.size() > 256)
            return nullptr;
        if (down.normalize() <= 0 || down.z() > -0.5f)
            return nullptr;
        float top = rest[0] * down, bottom = top;
        for (const auto& at : rest)
        {
            if (!at.valid())
                return nullptr;
            top = std::min(top, at * down);
            bottom = std::max(bottom, at * down);
        }
        const float height = bottom - top;
        // Which way it is wide: between the two that are furthest apart across.
        osg::Vec3f across, begin;
        for (const auto& a : rest)
            for (const auto& b : rest)
            {
                const osg::Vec3f way = b - a - down * ((b - a) * down);
                if (way.length2() > across.length2() * 1.0001f)
                {
                    across = way;
                    begin = a;
                }
            }
        const float width = across.normalize();
        if (height < 8 || width < 8)
            return nullptr;
        const osg::Vec3f front = across ^ down;
        for (const auto& at : rest)
            if (std::abs((at - begin) * front) > 0.04f * (width + height))
                return nullptr;

        auto pattern = std::make_shared<ClothPattern>();
        pattern->mCorner = begin + down * (top - begin * down);
        pattern->mAcross = across * width;
        pattern->mDown = down * height;

        // Its triangles, by the side they face, must fill the rectangle.
        struct Collect
        {
            std::vector<std::array<unsigned, 3>> mTriangles;
            void operator()(unsigned a, unsigned b, unsigned c) { mTriangles.push_back({ a, b, c }); }
        } collect;
        for (const auto& primitives : source.getPrimitiveSetList())
        {
            const unsigned count = primitives->getNumIndices();
            if (primitives->getMode() == GL_TRIANGLES)
                for (unsigned i = 0; i + 2 < count; i += 3)
                    collect(primitives->index(i), primitives->index(i + 1), primitives->index(i + 2));
            else if (primitives->getMode() == GL_TRIANGLE_STRIP)
                for (unsigned i = 0; i + 2 < count; ++i)
                    collect(primitives->index(i), primitives->index(i + 1 + i % 2), primitives->index(i + 2 - i % 2));
            else
                return nullptr;
        }
        std::array<float, 2> area{};
        std::array<std::vector<bool>, 2> used{ std::vector<bool>(rest.size()), std::vector<bool>(rest.size()) };
        for (const auto& triangle : collect.mTriangles)
        {
            if (std::max({ triangle[0], triangle[1], triangle[2] }) >= rest.size())
                return nullptr;
            const osg::Vec3f face
                = (rest[triangle[1]] - rest[triangle[0]]) ^ (rest[triangle[2]] - rest[triangle[0]]);
            const float size = 0.5f * (face * front);
            const unsigned side = size > 0 ? 0 : 1;
            area[side] += std::abs(size);
            for (const unsigned vertex : triangle)
                used[side][vertex] = true;
        }
        for (unsigned side = 0; side < 2; ++side)
        {
            if (area[side] < 1e-3f)
                continue;
            if (std::abs(area[side] / (width * height) - 1) > 0.04f)
                return nullptr;
            Side cut;
            cut.mFacing = side == 0 ? 1.f : -1.f;
            cut.mUV.resize(source.getNumTexCoordArrays());
            for (unsigned set = 0; set < cut.mUV.size(); ++set)
            {
                const auto* uv = dynamic_cast<const osg::Vec2Array*>(source.getTexCoordArray(set));
                if (!uv || uv->size() != rest.size())
                    continue;
                // What lies evenly on the rectangle: least squares over it.
                double n = 0, a = 0, b = 0, aa = 0, ab = 0, bb = 0;
                std::array<double, 2> sum{}, sumA{}, sumB{};
                const auto place = [&](unsigned i) {
                    const osg::Vec3f from = rest[i] - pattern->mCorner;
                    return osg::Vec2f(from * across / width, from * down / height);
                };
                for (unsigned i = 0; i < rest.size(); ++i)
                {
                    if (!used[side][i])
                        continue;
                    const osg::Vec2f at = place(i);
                    n += 1;
                    a += at.x();
                    b += at.y();
                    aa += at.x() * at.x();
                    ab += at.x() * at.y();
                    bb += at.y() * at.y();
                    for (unsigned j = 0; j < 2; ++j)
                    {
                        sum[j] += (*uv)[i][j];
                        sumA[j] += (*uv)[i][j] * at.x();
                        sumB[j] += (*uv)[i][j] * at.y();
                    }
                }
                const double caa = aa - a * a / n, cab = ab - a * b / n, cbb = bb - b * b / n;
                const double whole = caa * cbb - cab * cab;
                if (n < 4 || whole < 1e-9)
                    return nullptr;
                std::array<osg::Vec2f, 3> fit;
                for (unsigned j = 0; j < 2; ++j)
                {
                    const double ca = sumA[j] - a * sum[j] / n, cb = sumB[j] - b * sum[j] / n;
                    const double alongA = (ca * cbb - cb * cab) / whole, alongB = (cb * caa - ca * cab) / whole;
                    fit[1][j] = static_cast<float>(alongA);
                    fit[2][j] = static_cast<float>(alongB);
                    fit[0][j] = static_cast<float>((sum[j] - alongA * a - alongB * b) / n);
                }
                for (unsigned i = 0; i < rest.size(); ++i)
                    if (used[side][i])
                    {
                        const osg::Vec2f at = place(i);
                        if ((fit[0] + fit[1] * at.x() + fit[2] * at.y() - (*uv)[i]).length() > 0.03f)
                            return nullptr;
                    }
                cut.mUV[set] = fit;
            }
            pattern->mSides.push_back(std::move(cut));
        }
        if (pattern->mSides.empty() || (normals && normals->size() != rest.size()))
            return nullptr;
        return pattern;
    }

    Cloth::Cloth(const osg::Vec3d& corner, const osg::Vec3f& across, const osg::Vec3f& down, const ClothWind& wind)
        : mCorner(corner)
        , mAcrossWay(across)
        , mDownWay(down)
    {
        mWidth = mAcrossWay.normalize();
        mHeight = mDownWay.normalize();
        mFront = mAcrossWay ^ mDownWay;
        mFront.normalize();
        mCellX = mWidth / (Columns - 1);
        mCellY = mHeight / (Rows - 1);
        for (auto& side : mRoom)
            side.fill(mHeight);
        for (auto& side : mBeside)
            side.fill(mHeight);
        // It has been blowing before anyone looked: leaning as the wind holds it.
        const osg::Vec3f blown = wind.gustAt(corner);
        const float push = blown * mFront, force = drag * push * std::abs(push);
        float lean = 0;
        for (int i = 0; i < 12; ++i)
            lean += 0.5f * (std::atan2(force * std::cos(lean) * std::cos(lean), gravity) - lean);
        const osg::Vec3f hangs = mDownWay * std::cos(lean) + mFront * std::sin(lean);
        for (int row = 0; row < Rows; ++row)
            for (int column = 0; column < Columns; ++column)
            {
                const osg::Vec3f at = mAcrossWay * (column * mCellX) + hangs * (row * mCellY);
                const int i = row * Columns + column;
                mX[i] = mPX[i] = at.x();
                mY[i] = mPY[i] = at.y();
                mZ[i] = mPZ[i] = at.z();
            }
        mWX.fill(blown.x());
        mWY.fill(blown.y());
        mWZ.fill(blown.z());
        normals();
    }

    void Cloth::probe(const Probe& probe)
    {
        // Its own post stands close by; not nearer than the cloth is thick.
        constexpr float begin = 1.5f;
        const osg::Vec3f corner(mCorner);
        mFree = true;
        std::array<float, 2> open{};
        for (int height = 0; height < Heights; ++height)
        {
            const osg::Vec3f level = corner + mDownWay * (mHeight * (0.06f + 0.88f * height / (Heights - 1)));
            for (int side = 0; side < 2; ++side)
            {
                const float sign = side == 0 ? 1.f : -1.f;
                for (int column = 0; column < Across; ++column)
                {
                    const osg::Vec3f from = level + mAcrossWay * (mWidth * (0.08f + 0.84f * column / (Across - 1)));
                    const float reach = mHeight + 4;
                    const float room = begin
                        + (reach - begin)
                            * probe(from + mFront * (sign * begin), from + mFront * (sign * reach));
                    mRoom[side][height * Across + column] = std::max(room - 1.5f, 0.75f);
                    mFree &= room > reach - 0.01f;
                    open[side] += room / (reach * Across * Heights);
                }
                const osg::Vec3f edge = level + mAcrossWay * (side == 0 ? mWidth : 0.f);
                const float reach = 0.6f * mHeight;
                const float room = reach * probe(edge, edge + mAcrossWay * (sign * reach));
                mBeside[side][height] = std::max(room - 1.5f, 0.f);
                mFree &= room > reach - 0.01f;
            }
        }
        mOpen = std::clamp(1.2f * std::min(open[0], open[1]), 0.12f, 1.f);
    }

    bool Cloth::advance(double time, const ClothWind& wind, bool coarse)
    {
        if (mTime >= 0 && time <= mTime)
        {
            // Another game was loaded: time went back.
            if (time < mTime)
                mTime = time;
            return false;
        }
        const double passed = mTime < 0 ? 0 : std::min(time - mTime, 0.1);
        mTime = time;
        // Always the same steps, or it would be stiffer at a higher frame rate.
        const float h = coarse ? 1.f / 120 : 1.f / 240;
        mLeft += passed;
        if (mLeft < h)
            return false;

        // The wind changes little across a cloth: at a few places, evenly between.
        constexpr int wide = 4, high = 5;
        std::array<osg::Vec3f, wide * high> blow;
        const osg::Vec3f gust = wind.gustAt(mCorner);
        for (int row = 0; row < high; ++row)
            for (int column = 0; column < wide; ++column)
            {
                const int i = (row * (Rows - 1) / (high - 1)) * Columns + column * (Columns - 1) / (wide - 1);
                blow[row * wide + column] = wind.at(mCorner + osg::Vec3d(position(i)), gust);
            }
        if (mOpen < 1)
        {
            // Air does not blow into a wall or out of it, it only whirls there.
            const float stopped = (gust * mFront) * (1 - mOpen);
            for (auto& here : blow)
                here -= mFront * stopped;
        }
        for (int row = 0; row < Rows; ++row)
        {
            const float v = row * (high - 1.f) / (Rows - 1);
            const int j = std::min(static_cast<int>(v), high - 2);
            for (int column = 0; column < Columns; ++column)
            {
                const float u = column * (wide - 1.f) / (Columns - 1);
                const int i = std::min(static_cast<int>(u), wide - 2);
                const osg::Vec3f* const from = &blow[j * wide + i];
                const osg::Vec3f upper = from[0] + (from[1] - from[0]) * (u - i);
                const osg::Vec3f lower = from[wide] + (from[wide + 1] - from[wide]) * (u - i);
                const osg::Vec3f here = upper + (lower - upper) * (v - j);
                mWX[row * Columns + column] = here.x();
                mWY[row * Columns + column] = here.y();
                mWZ[row * Columns + column] = here.z();
            }
        }
        while (mLeft >= h)
        {
            mLeft -= h;
            normals();
            step(h);
        }
        normals();
        return true;
    }

    void Cloth::normals()
    {
        for (int row = 0; row < Rows; ++row)
        {
            const int here = row * Columns;
            const int above = std::max(row - 1, 0) * Columns, below = std::min(row + 1, Rows - 1) * Columns;
            std::array<float, Columns> ax, ay, az, bx, by, bz, x, y, z, scale;
            for (int i = 1; i + 1 < Columns; ++i)
            {
                ax[i] = mX[here + i + 1] - mX[here + i - 1];
                ay[i] = mY[here + i + 1] - mY[here + i - 1];
                az[i] = mZ[here + i + 1] - mZ[here + i - 1];
            }
            for (const int i : { 0, Columns - 1 })
            {
                const int from = here + (i == 0 ? 0 : Columns - 2);
                ax[i] = mX[from + 1] - mX[from];
                ay[i] = mY[from + 1] - mY[from];
                az[i] = mZ[from + 1] - mZ[from];
            }
            for (int i = 0; i < Columns; ++i)
            {
                bx[i] = mX[below + i] - mX[above + i];
                by[i] = mY[below + i] - mY[above + i];
                bz[i] = mZ[below + i] - mZ[above + i];
            }
            for (int i = 0; i < Columns; ++i)
            {
                x[i] = ay[i] * bz[i] - az[i] * by[i];
                y[i] = az[i] * bx[i] - ax[i] * bz[i];
                z[i] = ax[i] * by[i] - ay[i] * bx[i];
                scale[i] = 1.f / std::sqrt(x[i] * x[i] + y[i] * y[i] + z[i] * z[i] + 1e-12f);
            }
            for (int i = 0; i < Columns; ++i)
            {
                mNX[here + i] = x[i] * scale[i];
                mNY[here + i] = y[i] * scale[i];
                mNZ[here + i] = z[i] * scale[i];
            }
        }
    }

    void Cloth::step(float h)
    {
        const float h2 = h * h, inverse = 1.f / h;
        // The upper edge is held.
        for (int i = Columns; i < Count; ++i)
        {
            const float vx = (mX[i] - mPX[i]) * inverse, vy = (mY[i] - mPY[i]) * inverse, vz = (mZ[i] - mPZ[i]) * inverse;
            const float rx = mWX[i] - vx, ry = mWY[i] - vy, rz = mWZ[i] - vz;
            const float against = rx * mNX[i] + ry * mNY[i] + rz * mNZ[i];
            const float push = drag * std::abs(against) * against;
            const float along = skin * std::sqrt(rx * rx + ry * ry + rz * rz);
            const float ax = push * mNX[i] + along * (rx - against * mNX[i]);
            const float ay = push * mNY[i] + along * (ry - against * mNY[i]);
            const float az = push * mNZ[i] + along * (rz - against * mNZ[i]) - gravity;
            // Its threads rub: a little of any movement is lost.
            const float keep = 1.f - 0.35f * h;
            mPX[i] = mX[i];
            mPY[i] = mY[i];
            mPZ[i] = mZ[i];
            mX[i] += vx * h * keep + ax * h2;
            mY[i] += vy * h * keep + ay * h2;
            mZ[i] += vz * h * keep + az * h2;
        }

        const float slant = std::sqrt(mCellX * mCellX + mCellY * mCellY);
        const Points across{ mX.data(), mY.data(), mZ.data() };
        for (int row = 1; row < Rows; ++row)
        {
            const int here = row * Columns, above = here - Columns;
            const float held = row == 1 ? 0.f : 0.5f;
            hold<Columns>(across, above, here, mCellY, held, 1 - held);
            hold<Columns - 1>(across, above, here + 1, slant, 0.2f * held, 0.2f * (1 - held));
            hold<Columns - 1>(across, above + 1, here, slant, 0.2f * held, 0.2f * (1 - held));
            // It does not like to bend.
            if (row >= 2)
                hold<Columns>(across, above - Columns, here, 2 * mCellY, row == 2 ? 0.f : 0.004f, 0.004f);
        }
        // The same along the other edge, turned so that rows lie side by side.
        alignas(32) Values x, y, z;
        for (int row = 0; row < Rows; ++row)
            for (int column = 0; column < Columns; ++column)
            {
                x[column * Rows + row] = mX[row * Columns + column];
                y[column * Rows + row] = mY[row * Columns + column];
                z[column * Rows + row] = mZ[row * Columns + column];
            }
        const Points down{ x.data(), y.data(), z.data() };
        for (int first = 0; first < 2; ++first)
            for (int column = first; column + 1 < Columns; column += 2)
                hold<Rows - 1>(down, column * Rows + 1, (column + 1) * Rows + 1, mCellX, 0.5f, 0.5f);
        for (int column = 0; column + 2 < Columns; ++column)
            hold<Rows - 1>(down, column * Rows + 1, (column + 2) * Rows + 1, 2 * mCellX, 0.005f, 0.005f);
        // Nothing gets further from where its thread is held than that is long.
        for (int row = 1; row < Rows; ++row)
        {
            const float longest = 1.01f * row * mCellY;
            std::array<float, Columns> dx, dy, dz, share;
            for (int column = 0; column < Columns; ++column)
            {
                dx[column] = x[column * Rows + row] - mX[column];
                dy[column] = y[column * Rows + row] - mY[column];
                dz[column] = z[column * Rows + row] - mZ[column];
            }
            for (int column = 0; column < Columns; ++column)
                share[column] = std::min(longest
                        / std::sqrt(dx[column] * dx[column] + dy[column] * dy[column] + dz[column] * dz[column] + 1e-9f),
                    1.f);
            for (int column = 0; column < Columns; ++column)
            {
                mX[row * Columns + column] = mX[column] + dx[column] * share[column];
                mY[row * Columns + column] = mY[column] + dy[column] * share[column];
                mZ[row * Columns + column] = mZ[column] + dz[column] * share[column];
            }
        }
        if (!mFree)
            keepClear();
    }

    void Cloth::keepClear()
    {
        for (int i = Columns; i < Count; ++i)
        {
            const osg::Vec3f at = position(i);
            const float across = at * mAcrossWay, down = at * mDownWay, out = at * mFront;
            const float v = std::clamp((down / mHeight - 0.06f) / 0.88f, 0.f, 1.f) * (Heights - 1);
            const int height = std::min(static_cast<int>(v), Heights - 2);
            const float u = std::clamp((across / mWidth - 0.08f) / 0.84f, 0.f, 1.f) * (Across - 1);
            const int column = std::min(static_cast<int>(u), Across - 2);
            const float du = u - column, dv = v - height;
            const auto& room = mRoom[out > 0 ? 0 : 1];
            const float* const from = &room[height * Across + column];
            const float most = (from[0] + (from[1] - from[0]) * du) * (1 - dv)
                + (from[Across] + (from[Across + 1] - from[Across]) * du) * dv;
            osg::Vec3f back;
            if (std::abs(out) > most)
                back -= mFront * (out > 0 ? out - most : out + most);
            const float past = across > mWidth ? across - mWidth : across < 0 ? across : 0.f;
            if (past != 0)
            {
                const auto& beside = mBeside[past > 0 ? 0 : 1];
                const float least = beside[height] + (beside[height + 1] - beside[height]) * dv;
                if (std::abs(past) > least)
                    back -= mAcrossWay * (past > 0 ? past - least : past + least);
            }
            if (back.length2() == 0)
                continue;
            mX[i] += back.x();
            mY[i] += back.y();
            mZ[i] += back.z();
            // It rests against what it touches rather than sliding over it.
            mPX[i] += (mX[i] - mPX[i]) * 0.4f;
            mPY[i] += (mY[i] - mPY[i]) * 0.4f;
            mPZ[i] += (mZ[i] - mPZ[i]) * 0.4f;
        }
    }

    namespace
    {
        ClothWind sWind;
        std::atomic<bool> sEnabled{ false };
        Cloth::Probe sProbe;
        double sLastProbe = -1;

        // Does what it is given, one after another.
        class Mover
        {
        public:
            ~Mover()
            {
                {
                    const std::lock_guard lock(mMutex);
                    mStop = true;
                }
                mWake.notify_all();
                if (mThread.joinable())
                    mThread.join();
            }

            void add(std::function<void()> work)
            {
                {
                    const std::lock_guard lock(mMutex);
                    if (!mThread.joinable())
                        mThread = std::thread([this] { run(); });
                    mWork.push_back(std::move(work));
                }
                mWake.notify_one();
            }

        private:
            void run()
            {
                std::unique_lock lock(mMutex);
                while (true)
                {
                    mWake.wait(lock, [&] { return mStop || !mWork.empty(); });
                    if (mStop)
                        return;
                    const auto work = std::move(mWork.front());
                    mWork.pop_front();
                    lock.unlock();
                    work();
                    lock.lock();
                }
            }

            std::mutex mMutex;
            std::condition_variable mWake;
            std::deque<std::function<void()>> mWork;
            std::thread mThread;
            bool mStop = false;
        };

        Mover& mover()
        {
            static Mover instance;
            return instance;
        }

        struct ReachCallback : osg::Drawable::ComputeBoundingBoxCallback
        {
            osg::BoundingBox mBox;
            osg::BoundingBox computeBound(const osg::Drawable&) const override { return mBox; }
        };
    }

    // What both threads use: the mover while mBusy, else the one that culls.
    // The three geometries take turns: one is still drawn, one is shown now,
    // one is written.
    struct ClothBody::Shared
    {
        std::shared_ptr<const ClothPattern> mPattern;
        Cloth mCloth;
        osg::Matrixd mLocalFromWorld;
        osg::Vec3f mCorner;
        std::array<osg::ref_ptr<osg::Geometry>, 3> mGeometry;
        std::vector<float> mHanded; // For each side.
        std::atomic<bool> mBusy{ false };
        bool mMoved = false;

        Shared(std::shared_ptr<const ClothPattern> pattern, const osg::Vec3d& corner)
            : mPattern(std::move(pattern))
            , mCloth(corner, mPattern->mAcross, mPattern->mDown, sWind)
        {
        }

        void write(osg::Geometry& to) const
        {
            auto& positions = static_cast<osg::Vec3Array&>(*to.getVertexArray());
            auto& normals = static_cast<osg::Vec3Array&>(*to.getNormalArray());
            auto* tangents = static_cast<osg::Vec4Array*>(to.getTexCoordArray(7));
            for (int i = 0; i < Cloth::Count; ++i)
            {
                const osg::Vec3f at = mCorner + osg::Matrixd::transform3x3(mCloth.position(i), mLocalFromWorld);
                osg::Vec3f normal = osg::Matrixd::transform3x3(mCloth.normal(i), mLocalFromWorld);
                normal.normalize();
                for (std::size_t side = 0; side < mPattern->mSides.size(); ++side)
                {
                    positions[side * Cloth::Count + i] = at;
                    normals[side * Cloth::Count + i] = normal * mPattern->mSides[side].mFacing;
                }
                if (!tangents)
                    continue;
                const int row = i / Cloth::Columns, column = i % Cloth::Columns;
                const osg::Vec3f across = (mCloth.position(i + (column + 1 < Cloth::Columns ? 1 : 0))
                                              - mCloth.position(i - (column > 0 ? 1 : 0)))
                    * ((column > 0 && column + 1 < Cloth::Columns ? 0.5f : 1.f) * (Cloth::Columns - 1));
                const osg::Vec3f down = (mCloth.position(i + (row + 1 < Cloth::Rows ? Cloth::Columns : 0))
                                            - mCloth.position(i - (row > 0 ? Cloth::Columns : 0)))
                    * ((row > 0 && row + 1 < Cloth::Rows ? 0.5f : 1.f) * (Cloth::Rows - 1));
                for (std::size_t side = 0; side < mPattern->mSides.size(); ++side)
                {
                    // Where the picture runs to its right.
                    const auto& uv = mPattern->mSides[side].mUV;
                    osg::Vec3f way = across;
                    if (!uv.empty() && uv[0])
                    {
                        const auto& fit = *uv[0];
                        const float whole = fit[1].x() * fit[2].y() - fit[2].x() * fit[1].y();
                        way = (across * fit[2].y() - down * fit[1].y()) * (whole < 0 ? -1.f : 1.f);
                    }
                    way = osg::Matrixd::transform3x3(way, mLocalFromWorld);
                    way -= normal * (way * normal);
                    way.normalize();
                    (*tangents)[side * Cloth::Count + i] = osg::Vec4f(way, mHanded[side]);
                }
            }
            positions.dirty();
            normals.dirty();
            if (tangents)
                tangents->dirty();
            to.osg::Drawable::dirtyGLObjects();
        }
    };

    ClothWind& ClothBody::wind()
    {
        return sWind;
    }

    void ClothBody::setEnabled(bool enabled)
    {
        sEnabled.store(enabled, std::memory_order_relaxed);
    }

    bool ClothBody::enabled()
    {
        return sEnabled.load(std::memory_order_relaxed);
    }

    void ClothBody::setProbe(Cloth::Probe probe)
    {
        sProbe = std::move(probe);
    }

    ClothBody::ClothBody(std::shared_ptr<const ClothPattern> pattern, const osg::Vec3d& origin,
        const osg::Matrixd& worldFromLocal, const osg::Geometry& source)
        : mShared(std::make_shared<Shared>(pattern, origin + osg::Vec3d(pattern->mCorner)))
        , mWorldFromLocal(worldFromLocal)
    {
        auto& shared = *mShared;
        shared.mLocalFromWorld = osg::Matrixd::inverse(worldFromLocal);
        shared.mCorner = shared.mCloth.corner() * shared.mLocalFromWorld;
        const float reach = 1.05f * pattern->mDown.length() + 4;
        for (const float along : { 0.f, 1.f })
            for (const float x : { -reach, reach })
                for (const float y : { -reach, reach })
                    for (const float z : { -reach, reach })
                        mReach.expandBy(osg::Vec3f(
                            (shared.mCloth.corner() + osg::Vec3d(pattern->mAcross * along + osg::Vec3f(x, y, z)))
                            * shared.mLocalFromWorld));

        const std::size_t sides = pattern->mSides.size();
        osg::ref_ptr<osg::DrawElementsUShort> elements = new osg::DrawElementsUShort(GL_TRIANGLES);
        for (std::size_t side = 0; side < sides; ++side)
            for (int row = 0; row + 1 < Cloth::Rows; ++row)
                for (int column = 0; column + 1 < Cloth::Columns; ++column)
                {
                    const auto a = static_cast<GLushort>(side * Cloth::Count + row * Cloth::Columns + column);
                    const GLushort b = a + 1, c = a + Cloth::Columns, d = c + 1;
                    // Counterclockwise as seen from the side it faces.
                    if (pattern->mSides[side].mFacing > 0)
                        for (const GLushort index : { a, b, d, a, d, c })
                            elements->push_back(index);
                    else
                        for (const GLushort index : { a, d, b, a, c, d })
                            elements->push_back(index);
                }
        const auto* sourceTangents = dynamic_cast<const osg::Vec4Array*>(source.getTexCoordArray(7));
        for (std::size_t side = 0; side < sides; ++side)
            shared.mHanded.push_back(1.f);
        if (sourceTangents)
            for (std::size_t side = 0; side < sides; ++side)
            {
                // The way that the picture runs down, against how it runs right.
                const auto& uv = pattern->mSides[side].mUV;
                if (uv.empty() || !uv[0])
                    continue;
                const auto& fit = *uv[0];
                const float whole = fit[1].x() * fit[2].y() - fit[2].x() * fit[1].y();
                shared.mHanded[side] = whole * pattern->mSides[side].mFacing < 0 ? -1.f : 1.f;
            }
        for (auto& geometry : shared.mGeometry)
        {
            geometry = new osg::Geometry;
            geometry->setName(source.getName());
            // Not DYNAMIC: the next frame would wait until one with such a thing in it is drawn, and taking
            // turns sees to it already that none is written while it is drawn.
            geometry->setDataVariance(osg::Object::STATIC);
            geometry->setSupportsDisplayList(false);
            geometry->setUseVertexBufferObjects(true);
            geometry->setCullingActive(false);
            osg::ref_ptr<osg::VertexBufferObject> moving(new osg::VertexBufferObject);
            moving->setUsage(GL_DYNAMIC_DRAW_ARB);
            const auto add = [&](osg::Array* array) {
                array->setVertexBufferObject(moving);
                return array;
            };
            geometry->setVertexArray(add(new osg::Vec3Array(static_cast<unsigned>(sides * Cloth::Count))));
            geometry->setNormalArray(
                add(new osg::Vec3Array(static_cast<unsigned>(sides * Cloth::Count))), osg::Array::BIND_PER_VERTEX);
            for (unsigned set = 0; set < source.getNumTexCoordArrays(); ++set)
            {
                if (set == 7 && sourceTangents)
                    geometry->setTexCoordArray(7, add(new osg::Vec4Array(static_cast<unsigned>(sides * Cloth::Count))),
                        osg::Array::BIND_PER_VERTEX);
                else if (std::all_of(pattern->mSides.begin(), pattern->mSides.end(),
                             [&](const auto& side) { return set < side.mUV.size() && side.mUV[set].has_value(); }))
                {
                    osg::ref_ptr<osg::Vec2Array> places = new osg::Vec2Array;
                    for (const auto& side : pattern->mSides)
                        for (int i = 0; i < Cloth::Count; ++i)
                            places->push_back((*side.mUV[set])[0]
                                + (*side.mUV[set])[1] * (float(i % Cloth::Columns) / (Cloth::Columns - 1))
                                + (*side.mUV[set])[2] * (float(i / Cloth::Columns) / (Cloth::Rows - 1)));
                    geometry->setTexCoordArray(set, places, osg::Array::BIND_PER_VERTEX);
                }
            }
            geometry->addPrimitiveSet(elements);
            osg::ref_ptr<ReachCallback> callback = new ReachCallback;
            callback->mBox = mReach;
            geometry->setComputeBoundingBoxCallback(callback);
            // Worked out now, not by whichever thread asks first.
            geometry->getBound();
        }
        shared.write(*shared.mGeometry[0]);
    }

    ClothBody::~ClothBody() = default;

    osg::Geometry& ClothBody::current()
    {
        return *mShared->mGeometry[mCurrent];
    }

    osg::Geometry& ClothBody::next(double time, double distance)
    {
        auto& shared = *mShared;
        // Not ready yet: it stays as it is for a frame, rather than that waits.
        if (shared.mBusy.load(std::memory_order_acquire))
            return current();
        if (mWritten && shared.mMoved)
            mCurrent = (mCurrent + 1) % 3;
        mWritten = false;
        // Walls, soon after it came and again once all around it is there. One
        // flag in a frame.
        if (sProbe && mProbes < 3 && sLastProbe != time
            && (mProbed < 0 || time < mProbed || time - mProbed > (mProbes == 1 ? 3 : 15)))
        {
            shared.mCloth.probe(sProbe);
            sLastProbe = mProbed = time;
            ++mProbes;
        }
        shared.mBusy.store(true, std::memory_order_relaxed);
        mWritten = true;
        mover().add([body = mShared, time, wind = sWind, coarse = distance > 1800, to = (mCurrent + 1) % 3] {
            body->mMoved = body->mCloth.advance(time, wind, coarse);
            if (body->mMoved)
                body->write(*body->mGeometry[to]);
            body->mBusy.store(false, std::memory_order_release);
        });
        return current();
    }
}
