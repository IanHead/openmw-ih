#include "particles.hpp"

#include <components/nifosg/particle.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>

namespace RenderAssets
{
    void WindPath::advance(double time, double strength)
    {
        constexpr double calm = 5, apart = 0.25;
        const double step = time - mNow.mTime;
        if (mCount == 0 || step < 0 || step > 2)
        {
            mStrength = strength;
            mNow = { time, 0 };
            mPast[0] = mNow;
            mCount = 1;
            return;
        }
        mStrength += (strength - mStrength) * (1 - std::exp(-step / calm));
        mNow = { time, mNow.mWay + step * mStrength };
        if (time - mPast[0].mTime < apart)
            return;
        std::copy_backward(mPast.begin(), mPast.end() - 1, mPast.end());
        mPast[0] = mNow;
        mCount = std::min(mCount + 1, mPast.size());
    }

    double WindPath::blown(double seconds) const
    {
        const double from = mNow.mTime - seconds;
        Entry later = mNow;
        for (std::size_t i = 0; i < mCount; ++i)
        {
            const Entry& entry = mPast[i];
            if (entry.mTime <= from)
            {
                const double span = later.mTime - entry.mTime;
                const double part = span > 1e-9 ? (from - entry.mTime) / span : 1;
                return mNow.mWay - (entry.mWay + (later.mWay - entry.mWay) * part);
            }
            later = entry;
        }
        // Before anything is known it blew as it does now.
        return mNow.mWay - later.mWay + (later.mTime - from) * mStrength;
    }

    namespace
    {
        // The smoke of a chimney or a vent: puffs that leave it one after
        // another, drift off with the wind, turn, grow and dissolve. All about a
        // puff follows from its number and the time, in the world: nothing of it
        // depends on the viewer or on what was drawn before.
        std::uint32_t importPuffs(const osgParticle::ParticleSystem& source, const osg::Vec3d& mouth,
            const osg::Matrixd& viewFromModel, double size, const Plume& plume, double time, double alive,
            std::vector<Render::Vertex>& vertices)
        {
            // Out of the ground comes steam, in larger puffs than out of any
            // chimney. It is gone sooner, and fewer of them do.
            const bool steam = size > 55;
            const int puffs = steam ? 14 : 28;
            const double life = steam ? 6 : 9, interval = life / puffs;
            if (vertices.size() < static_cast<std::size_t>(puffs) * 4)
                return 0;
            const osg::Vec3d from = mouth * viewFromModel;
            const osg::Matrixd viewFromWorld = osg::Matrixd::inverse(plume.mWorldFromModel) * viewFromModel;
            const double scale = osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), viewFromModel).length();
            if (!from.valid() || !viewFromWorld.valid() || scale <= 0)
                return 0;
            const std::uint32_t kind = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&source) >> 5) % 509;
            const double own = kind * 0.73;
            const double strength = plume.mWind.length();
            const osg::Vec3d windward = strength > 1e-6 ? plume.mWind / strength
                                                        : osg::Matrixd::transform3x3(osg::Vec3d(1, 0, 0), viewFromWorld);
            const osg::Vec3d crosswind = windward ^ plume.mUp;
            const double pace = 88;
            const double narrow = 0.42 * std::min(size, 90.0) * scale;
            // How far the gusts have blown up to a moment.
            const auto blown = [&](double t) {
                return t - 0.3 / 0.9 * std::cos(0.9 * t + own) - 0.22 / 2.1 * std::cos(2.1 * t + 2.3 * own);
            };
            const double clock = time + own * interval;
            const auto newest = static_cast<std::int64_t>(std::floor(clock / interval));
            const double dense = steam ? 0.7 : 0.3 + 0.3 * std::clamp((size - 10) / 25, 0.0, 1.0);
            std::uint32_t count = 0;
            // The oldest first, always: they never change places.
            for (int i = puffs - 1; i >= 0; --i)
            {
                const std::int64_t number = newest - i;
                const double age = clock - number * interval, part = age / life;
                if (part >= 1)
                    continue;
                const auto random = [&](std::uint32_t salt) {
                    std::uint32_t h = (static_cast<std::uint32_t>(number) + kind * 7919u) * 2654435761u + salt * 0x9e3779b1u;
                    h = (h ^ (h >> 15)) * 0x85ebca6bu;
                    h ^= h >> 13;
                    return (h & 0xffff) / 65536.0;
                };
                const double risen = pace * age * (1 - 0.22 * part), born = time - age;
                // The wind takes hold of it little by little.
                const double taken = age - 1.5 * (1 - std::exp(-age / 1.5));
                const double gust = age > 1e-3 ? (blown(time) - blown(born)) / age : 1;
                // All of it that has blown on this one, not how it blows now:
                // else the whole plume would swing as one with every change.
                const double wind = strength <= 0 ? 0
                    : plume.mWindPath && age > 1e-3 ? 0.25 + 0.75 * plume.mWindPath->blown(age) / age
                                                    : strength;
                // The air it left in swings to and fro; those before and after
                // it left in almost the same.
                const double swing = std::sin(1.1 * born + own) + 0.5 * std::sin(2.3 * born + 1.7 * own);
                const double sway = std::cos(0.9 * born + 2.1 * own) + 0.4 * std::sin(1.9 * born + own);
                const double broad = (1.2 + 0.85 * age) * (0.85 + 0.3 * random(1)), reach = narrow * broad;
                // The wind carries some further than others.
                const double light = 0.86 + 0.28 * random(11);
                const double turn = 2 * osg::PI * random(2), off = 0.3 * reach * std::sqrt(random(3)) * std::min(age, 1.0);
                const osg::Vec3d center = from + plume.mUp * risen
                    + windward * (64 * wind * light * gust * taken + 0.06 * risen * sway + off * std::cos(turn))
                    + crosswind * (0.09 * risen * swing + off * std::sin(turn));
                const double away = center.length();
                if (!center.valid() || away < 1e-3)
                    continue;
                // Gone before the viewer stands in it.
                const double clear = std::clamp((away / reach - 0.5) / 1.3, 0.0, 1.0), begun = std::min(part / 0.05, 1.0);
                const double shown = alive * clear * clear * (3 - 2 * clear) * begun * begun * (3 - 2 * begun);
                if (shown <= 0.004)
                    continue;
                const osg::Vec3d facing = center / -away;
                osg::Vec3d right = osg::Vec3d(0, 1, 0) ^ facing;
                if (right.normalize() < 1e-3)
                    right = osg::Vec3d(1, 0, 0);
                const osg::Vec3d up = facing ^ right;
                // Its pattern stands in the world and turns slowly.
                osg::Vec3d about(random(4) - 0.5, random(5) - 0.5, random(6) - 0.5);
                if (about.normalize() < 1e-3)
                    about = osg::Vec3d(0, 0, 1);
                const osg::Quat turned((0.1 + 0.16 * random(7)) * age, about);
                const osg::Vec3d place(60 * random(8), 60 * random(9), 60 * random(10));
                constexpr std::array<std::array<float, 2>, 4> uv{ { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } } };
                for (unsigned j = 0; j < 4; ++j)
                {
                    const osg::Vec3d corner = right * (uv[j][0] * 2 - 1) + up * (uv[j][1] * 2 - 1);
                    const osg::Vec3d at = center + corner * reach;
                    const osg::Vec3d pattern = turned * osg::Matrixd::transform3x3(viewFromWorld, corner) + place;
                    auto& vertex = vertices[count * 4 + j];
                    vertex.mPosition
                        = { static_cast<float>(at.x()), static_cast<float>(at.y()), static_cast<float>(at.z()) };
                    vertex.mUV = uv[j];
                    for (unsigned channel = 0; channel < 4; ++channel)
                        vertex.mColor[channel]
                            = static_cast<std::uint8_t>(std::clamp(plume.mColor[channel], 0.f, 1.f) * 255.f + .5f);
                    vertex.mAlpha = static_cast<float>(shown);
                    // The same smoke, spread ever wider. Below zero: steam.
                    vertex.mMaskUV = { static_cast<float>((steam ? -1 : 1) * dense / std::pow(broad, 0.55)), static_cast<float>(part) };
                    // -1000: a puff (puffSmoke).
                    vertex.mUV2 = { static_cast<float>(reach), -1000 };
                    vertex.mNormal = { static_cast<float>(pattern.x()), static_cast<float>(pattern.y()),
                        static_cast<float>(pattern.z()) };
                }
                ++count;
            }
            return count * 6;
        }

        // The fire that the living particles outline, as quads turned to the
        // viewer around its axis. mNormal: how far its pattern has risen, a
        // number of the quad's own, 0. mUV2: half its width, minus its height
        // over that. Zero when they are no fire that stands on a spot.
        std::uint32_t importFire(const osgParticle::ParticleSystem& source, const osg::Matrixd& viewFromModel,
            const std::vector<int>& order, double size, Plume& plume, double time, std::vector<Render::Vertex>& vertices)
        {
            // An atronach burns from head to foot, however little of it at once.
            const auto* nif = dynamic_cast<const NifOsg::ParticleSystem*>(&source);
            if (nif && nif->isAllOverBody())
                return 0;
            const double step = plume.mTime < 0 ? 0 : std::clamp(time - plume.mTime, 0.0, 0.1);
            osg::Vec3d base, way;
            double speed = 0;
            osg::Vec4f color;
            double weights = 0, height = 0, meanAge = 0, youngest = 1;
            std::uint32_t count = 0;
            for (int index : order)
            {
                const auto& particle = *source.getParticle(index);
                if (particle.getLifeTime() <= 0)
                    continue;
                const osg::Vec3d velocity = particle.getVelocity();
                base += osg::Vec3d(particle.getPosition()) - velocity * particle.getAge();
                way += velocity;
                height += velocity.length() * particle.getLifeTime();
                speed += velocity.length();
                meanAge += particle.getAge();
                youngest = std::min(youngest, particle.getAge() / particle.getLifeTime());
                color += particle.getCurrentColor();
                weights += 1;
                ++count;
            }
            if (count == 0 || !base.valid() || way.length2() < 1e-12)
                return 0;
            base /= weights;
            way.normalize();
            height /= weights;
            speed /= weights;
            meanAge /= weights;
            color /= static_cast<float>(weights);
            // Carried about, a fire leaves its flames behind: go by where it
            // moves to where it is now.
            const osg::Vec3d meanBase = base;
            const bool smoke = plume.mGrow;
            osg::Vec3d drift;
            double spread = 0, ages = 0;
            for (int index : order)
            {
                const auto& particle = *source.getParticle(index);
                if (particle.getLifeTime() <= 0)
                    continue;
                const osg::Vec3d from = osg::Vec3d(particle.getPosition()) - osg::Vec3d(particle.getVelocity()) * particle.getAge() - base;
                drift -= from * (particle.getAge() - meanAge);
                ages += (particle.getAge() - meanAge) * (particle.getAge() - meanAge);
                spread += from.length2();
            }
            spread = std::sqrt(spread / weights);
            if (count > 2 && ages > 1e-4)
            {
                drift /= ages;
                // The few flames of a wide fire seem to drift by chance, now
                // this way, now that; only what lasts is meant.
                plume.mDrift += (drift - plume.mDrift) * (1 - std::exp(-5 * step));
                const double sure = std::clamp(plume.mDrift.length() * meanAge / (size + plume.mRadius + 1e-6) - 0.5, 0.0, 1.0);
                drift = plume.mDrift * sure;
                base += drift * meanAge;
                spread *= 1 - sure;
            }
            else
                drift = {};
            // The emitter tells where a carried one is: the particles only where
            // it has been.
            const osg::Matrix* emitter = nif ? nif->followEmitter() : nullptr;
            if (emitter)
            {
                const osg::Vec3d at = osg::Vec3d(emitter->getTrans()) * plume.mWorldFromModel;
                // Kept even while it makes no fire yet: one that is seen first
                // on the move leaves its particles so far behind that only this
                // tells they are one trail.
                const bool lost = plume.mTracked < 0 || time - plume.mTracked > 1 || (at - plume.mLastAt).length() > 250;
                const double passed = lost ? 0 : std::clamp(time - plume.mTracked, 0.0, 0.1);
                const bool jumped = !plume.mBurning || lost;
                if (passed > 0)
                    plume.mPace = std::max(plume.mPace * std::exp(-3 * passed), (at - plume.mLastAt).length() / passed);
                if (passed > 0 || lost)
                {
                    plume.mLastAt = at;
                    plume.mTracked = time;
                }
                if (plume.mPace > 5)
                    plume.mHeld = true;
                const osg::Vec3d seat = base * osg::Matrixd::inverse(*emitter);
                if (!plume.mBurning)
                    plume.mSeat = plume.mHeld && spread > size ? osg::Vec3d() : seat;
                else if (plume.mPace < 5 && spread <= size)
                    plume.mSeat += (seat - plume.mSeat) * (1 - std::exp(-step));
                const osg::Vec3d carriedTo = plume.mSeat * osg::Matrixd(*emitter);
                const osg::Vec3d now = carriedTo * plume.mWorldFromModel;
                // Kept from the start: one that is picked up has a past too.
                if (jumped)
                {
                    plume.mTrail.fill(now);
                    plume.mTrailNow = now;
                    plume.mTrailed = 0;
                }
                plume.mTrailed += step / Plume::trailStep;
                while (plume.mTrailed >= 1)
                {
                    plume.mTrailed -= 1;
                    // Where it was at that very moment, between two frames.
                    const double since = std::clamp(plume.mTrailed * Plume::trailStep / std::max(step, 1e-6), 0.0, 1.0);
                    std::copy_backward(plume.mTrail.begin(), plume.mTrail.end() - 1, plume.mTrail.end());
                    plume.mTrail[0] = now + (plume.mTrailNow - now) * since;
                    ++plume.mShed;
                }
                plume.mTrailNow = now;
                if (plume.mHeld)
                {
                    base = carriedTo;
                    drift = {};
                    // Just stopped, what it left on its way still hangs there.
                    if (plume.mPace > 5 || spread > size)
                        spread = plume.mBurning ? plume.mRadius : std::min(spread, 0.6 * size);
                }
            }
            const bool held = emitter && plume.mHeld;
            if (smoke && emitter && !held)
            {
                // Smoke that speeds up on its way seems to leave one place after
                // another: its emitter tells that it stays. How wide it is shows
                // across its way.
                drift = {};
                const osg::Vec3d mouth(emitter->getTrans());
                spread = 0;
                for (int index : order)
                {
                    const auto& particle = *source.getParticle(index);
                    if (particle.getLifeTime() <= 0)
                        continue;
                    const osg::Vec3d from
                        = osg::Vec3d(particle.getPosition()) - osg::Vec3d(particle.getVelocity()) * particle.getAge() - meanBase;
                    spread += (from - way * (from * way)).length2();
                }
                spread = std::sqrt(spread / weights);
                base = meanBase + way * ((mouth - meanBase) * way);
                // What was guessed before counts for nothing.
                if (!plume.mPlaced)
                    plume.mBurning = false;
                plume.mPlaced = true;
            }
            // Flames all over a body or along a wall are no single fire.
            if (spread > 2.2 * size)
                return 0;
            const osg::Vec3d lean = drift * (-0.6 * height / std::max(1.0, std::max(drift.length(), 2 * height)));
            const auto ease = [&](auto& value, const auto& to, double rate) {
                value = plume.mBurning ? value + (to - value) * (1 - std::exp(-rate * step)) : to;
            };
            const bool moved = !held && plume.mBurning && (base - plume.mBase).length() > 6 * size;
            if (moved)
                plume.mBurning = false;
            // One that stays where it is settles on its mean place and size,
            // or it would slide and swell with every flame that comes or goes.
            const bool carried = drift.length2() > 0;
            plume.mSettled = carried || !plume.mBurning ? 0 : plume.mSettled + step;
            const double settling = 1 / (0.5 + plume.mSettled);
            ease(plume.mBase, base, carried ? 40 : settling);
            if (held)
                plume.mBase = base;
            ease(plume.mWay, way * height + lean, carried ? 3 : settling);
            ease(plume.mRadius, spread, std::min(settling, 0.7));
            ease(plume.mHeight, height, std::min(settling, 1.0));
            const float eased = plume.mBurning ? static_cast<float>(1 - std::exp(-2 * step)) : 1.f;
            plume.mColor += (color - plume.mColor) * eased;
            plume.mBurning = true;
            // It goes out when no new ones come.
            const double alive = std::clamp((0.95 - youngest) / 0.4, 0.0, 1.0);
            // Smoke starts narrower than its chimney and reaches further than
            // the game takes it.
            // Over a fire it leaves from all of it.
            const double half = smoke ? std::max(0.36 * size + 0.9 * plume.mRadius, 1.25 * plume.mOverFire)
                                      : 0.62 * size + plume.mRadius;
            plume.mHalf = half;
            // (Those of the game's candles are 2.5, of its torches 6 and more.)
            const bool candle = !smoke && size < 5.5;
            // Smoke comes off what burns, up through the flames.
            const bool lit = smoke && plume.mOverFire > 0;
            const osg::Vec3d root = lit ? plume.mFireBase : plume.mBase;
            const double tall = smoke
                ? std::max(2.1 * plume.mHeight + 2 * size, 6 * plume.mOverFire) + (plume.mBase - root).length()
                : 0.85 * plume.mHeight + 0.9 * size;
            // In half widths each second.
            double rising = smoke ? 0.5 + 0.45 * speed / half : 1.9 * (0.9 + plume.mHeight / half);
            // The pattern moves the faster the wider the plume gets. Smoke
            // drifts off at a metre or so a second, whatever the game shoots
            // out of its chimneys; only vents under pressure blow harder.
            if (smoke)
                rising = std::min(rising, 90 * std::max(1.0, std::pow(speed / 120, 2)) / (half + 0.2 * tall));
            // Hot gas rises at some 7 m/s times the root of the height in metres,
            // so that small flames are the quicker for their size.
            const double quick = 0.85 * (1.0 + std::clamp((100 - plume.mHeight) / 65, 0.0, 1.0));
            plume.mPhase = std::fmod(plume.mPhase + step * (smoke ? rising : quick * rising), 4096.0);
            // From below or above, what rises does not pass by but turns into
            // something else where it is: at the pace of a narrow plume, like a
            // torch's, that would be a whirl.
            plume.mCutPhase = std::fmod(plume.mCutPhase + step * (smoke ? std::min(rising, 0.8) : 0.85 * rising), 4096.0);

            osg::Vec3d up = plume.mWay;
            if (up.normalize() <= 0)
                return 0;
            osg::Vec3d sideOn = up ^ (std::abs(up.x()) < 0.9 ? osg::Vec3d(1, 0, 0) : osg::Vec3d(0, 1, 0));
            sideOn.normalize();
            const osg::Vec3d upView = osg::Matrixd::transform3x3(up, viewFromModel);
            if (smoke && emitter && !held && !lit && size > 10 && upView * plume.mUp > 0.5 * upView.length())
                return importPuffs(source, osg::Vec3d(emitter->getTrans()), viewFromModel, size, plume, time, alive, vertices);
            const double scale = upView.length();
            const osg::Vec3d center = root * viewFromModel;
            if (scale <= 0 || !center.valid())
                return 0;
            osg::Vec3d along = upView / scale;
            // Indoors smoke goes straight up; so it does outdoors but for the
            // wind. Jets that blow aside keep their way.
            if (held || (smoke && plume.mUp * along > (plume.mWind.length2() > 0 ? 0.8 : 0.3)))
                along = plume.mUp;
            // What rises from a carried one stays where it was let go: how far
            // behind it is at height y, in view space. Flames live a third of a
            // second. No longer than looks right at a run.
            const osg::Matrixd viewFromWorld
                = held ? osg::Matrixd::inverse(plume.mWorldFromModel) * viewFromModel : osg::Matrixd();
            const osg::Vec3d now = held ? plume.mBase * plume.mWorldFromModel : osg::Vec3d();
            const auto behind = [&](double y) {
                if (!held || y <= 0)
                    return osg::Vec3d();
                const double age = y * (smoke ? 2.2 : 0.32) / Plume::trailStep - plume.mTrailed;
                osg::Vec3d then;
                if (age < 0)
                    then = now + (plume.mTrail[0] - now) * (1 + age / std::max(plume.mTrailed, 1e-6));
                else
                {
                    const auto entry = std::min(static_cast<std::size_t>(age), plume.mTrail.size() - 2);
                    then = plume.mTrail[entry]
                        + (plume.mTrail[entry + 1] - plume.mTrail[entry]) * std::min(age - entry, 1.0);
                }
                const osg::Vec3d off = osg::Matrixd::transform3x3(then - now, viewFromWorld);
                const double most = (smoke ? 1.6 : 1.15) * y * tall * scale;
                return osg::Vec3d(off * (most / std::sqrt(most * most + off.length2() + 1e-9)));
            };
            // The way from its foot to its top, wind and all, in the world.
            osg::Vec3d chord = along + (smoke ? plume.mWind * 0.75 : osg::Vec3d()) + behind(1) / (tall * scale);
            chord.normalize();
            // Of smoke, its length without gusts, which bend but do not stretch it.
            const double length = held || !smoke ? tall * scale : (along + plume.mWind * 0.75).length() * tall * scale;
            osg::Vec3d toEye = -(center + (smoke ? chord : along) * (0.4 * length));
            toEye.normalize();
            // Seen from above or below, a plume of smoke turns its axis up the
            // screen; a fire is drawn as level cuts, a candle as a short drop.
            const double end = std::abs(chord * toEye);
            double above = std::clamp((end - (smoke ? 0.75 : 0.68)) / 0.24, 0.0, 1.0);
            above *= above * (3 - 2 * above);
            const double turned = candle ? above * 0.999 : 0;
            osg::Vec3d axis = along * (1 - turned) + osg::Vec3d(0, 1, 0) * turned;
            axis -= toEye * (axis * toEye) * turned;
            axis.normalize();
            osg::Vec3d right = (held && !smoke ? axis * (tall * scale) + behind(1) : axis) ^ toEye;
            right.normalize();
            const double shown = tall * (1 - (candle ? 0.6 : 0.0) * above);
            const auto packVertex = [](Render::Vertex& vertex, const osg::Vec3d& at) {
                vertex.mPosition
                    = { static_cast<float>(at.x()), static_cast<float>(at.y()), static_cast<float>(at.z()) };
            };
            // No two alike.
            const float own = static_cast<float>((reinterpret_cast<std::uintptr_t>(&source) >> 5) % 509) * 0.73f;
            constexpr unsigned layers = 5, tallest = 2, storeys = 16, cuts = 6, smokeCuts = 9, bends = 6, puffs = 22;
            if (vertices.size() < std::max(layers * bends + cuts, storeys + smokeCuts + puffs) * 4)
                return 0;
            if (vertices.size() < layers * 4)
                return 0;
            std::array<std::uint8_t, 4> packed;
            for (unsigned channel = 0; channel < 4; ++channel)
                packed[channel] = static_cast<std::uint8_t>(std::clamp(plume.mColor[channel], 0.f, 1.f) * 255.f + .5f);
            if (smoke)
            {
                const double heads = shown / half;
                // A torch only smokes a little, a chimney or a vent thickly.
                // Negative: lit by the fire below.
                const float dense = static_cast<float>(
                    lit ? -1.6 : 1.1 + 4.9 * std::clamp((size - 10) / 25, 0.0, 1.0));
                const double wide = 2.1 * (1 + 0.2 * heads);
                // A ribbon that follows the plume through the world as the
                // wind bends it, so that it leans the same way from wherever it
                // is seen, and turns only its face to the viewer. Seen end on
                // it would vanish: then it spreads across the screen instead,
                // the way the wind goes.
                osg::Vec3d aside = plume.mWind - toEye * (plume.mWind * toEye);
                if (aside.length2() < 0.01)
                    aside = osg::Vec3d(0, 1, 0) - toEye * toEye.y();
                aside.normalize();
                // Each bit of smoke keeps the push of the wind it left in, so
                // gusts climb the plume as waves instead of tilting all of it.
                const double strength = plume.mWind.length();
                const osg::Vec3d windward = strength > 0 ? plume.mWind / strength : osg::Vec3d();
                const osg::Vec3d crosswind = windward ^ along;
                const double gust = strength
                    * (1 + 0.3 * std::sin(0.9 * time + own) + 0.22 * std::sin(2.1 * time + 2.3 * own));
                constexpr double entries = 32;
                // As fast as its pattern, half way up.
                const double rises = std::clamp(tall / std::max(rising * (half + 0.115 * tall), 1e-3), 2.5, 14.0);
                if (plume.mCarried < 0)
                {
                    plume.mGusts.fill(static_cast<float>(gust));
                    plume.mCarried = 0;
                }
                plume.mCarried += step / rises * entries;
                while (plume.mCarried >= 1)
                {
                    std::copy_backward(plume.mGusts.begin(), plume.mGusts.end() - 1, plume.mGusts.end());
                    plume.mGusts[0] = static_cast<float>(gust);
                    plume.mCarried -= 1;
                }
                plume.mWave = std::fmod(plume.mWave + step / rises, 1000.0);
                const auto gustAt = [&](double y) {
                    const double at = y * entries - plume.mCarried;
                    if (at < 0)
                        return gust + (plume.mGusts[0] - gust) * (1 + at / std::max(plume.mCarried, 1e-6));
                    const auto entry = std::min(static_cast<std::size_t>(at), plume.mGusts.size() - 2);
                    return plume.mGusts[entry] + (plume.mGusts[entry + 1] - plume.mGusts[entry]) * (at - entry);
                };
                const auto spineAt = [&](double y) {
                    // Bends that rise with the smoke and widen; none indoors.
                    const double turn = 2 * osg::PI * (plume.mWave - y) + own;
                    const double sway = 0.085 * std::min(1.0, 2 * strength) * std::pow(y, 0.85);
                    const osg::Vec3d bend = crosswind * (sway * (std::sin(1.7 * turn) + 0.35 * std::sin(3.1 * turn + 1.3)))
                        + windward * (0.6 * sway * (std::sin(2.3 * turn + 2.1) + 0.3 * std::sin(3.7 * turn)));
                    return osg::Vec3d(center
                        + (along * y + windward * (0.75 * gustAt(y) * std::pow(y, 1.45)) + bend) * (tall * scale)
                        + behind(y));
                };
                // Looking up or down along it, level cuts take over from the
                // ribbon, which would show as the flat thing it is.
                double level = std::clamp((end - 0.62) / 0.2, 0.0, 1.0);
                level *= level * (3 - 2 * level);
                // A plume that the wind bends to the viewer is not looked down
                // into: there the cuts are seen edge on, as stripes.
                const auto steep = [&](osg::Vec3d at) {
                    at.normalize();
                    return std::clamp((std::abs(along * at) - 0.5) / 0.25, 0.0, 1.0);
                };
                // At each height as much of the ribbon as the cuts lack.
                const auto cutAt = [&](double y) { return level * steep(center + chord * (y * length)); };
                // Smoke of a torch on the move is no plume but a trail of puffs,
                // each left where it was let go whatever the bearer does next.
                double strewn = 0;
                if (held)
                {
                    for (const auto& place : plume.mTrail)
                        strewn = std::max(strewn, (place - now).length());
                    strewn = std::clamp((strewn - 8) / 20, 0.0, 1.0);
                    strewn *= strewn * (3 - 2 * strewn);
                }
                const bool ribbon = strewn < 1 && std::min(cutAt(0), cutAt(1)) < 1;
                // One flat strip along the plume: its rows lie alike, evenly
                // spaced, and only shift to the sides. Following each bend in
                // depth as well, they would fold over one another on screen.
                const osg::Vec3d run = chord * (held ? (spineAt(1) - center) * chord : length) + aside * (0.5 * above * tall * scale);
                // Square to the plane of the plume and the eye, or it would turn its
                // edge to the viewer.
                osg::Vec3d across = run ^ osg::Vec3d(-center);
                if (across.normalize() < 1e-3)
                    across = right;
                std::array<osg::Vec3d, storeys + 1> spine;
                if (ribbon)
                    for (unsigned i = 0; i <= storeys; ++i)
                    {
                        const double y = static_cast<double>(i) / storeys;
                        const osg::Vec3d straight = center + run * y;
                        spine[i] = straight + across * ((spineAt(y) - straight) * across);
                    }
                // Not while the viewer stands in it.
                const double before = std::clamp((osg::Vec3d(center + along * (0.3 * tall * scale)).length()
                    / (half * scale) - 3) / 6, 0.0, 1.0);
                const unsigned rows = ribbon ? storeys : 0;
                for (unsigned storey = 0; storey < rows; ++storey)
                    for (unsigned j = 0; j < 4; ++j)
                    {
                        const double x = j == 1 || j == 2 ? 1 : 0, y = (storey + (j >= 2 ? 1.0 : 0.0)) / storeys;
                        auto& vertex = vertices[storey * 4 + j];
                        packVertex(vertex, spine[storey + (j >= 2 ? 1 : 0)] + across * ((x * 2 - 1) * wide * half * scale));
                        vertex.mUV = { static_cast<float>(x), static_cast<float>(y) };
                        vertex.mColor = packed;
                        vertex.mAlpha = static_cast<float>(alive * before * (1 - strewn) * (1 - cutAt(y)));
                        vertex.mMaskUV = { dense, static_cast<float>(heads) };
                        vertex.mUV2 = { static_cast<float>(half * scale), static_cast<float>(-wide) };
                        vertex.mNormal = { static_cast<float>(plume.mPhase), own, 0 };
                    }
                unsigned drawn = 0;
                if (strewn > 0)
                {
                    constexpr double life = 2.2;
                    const auto puffAt = [&](std::size_t entry, double y) {
                        return osg::Vec3d(plume.mTrail[entry] * viewFromWorld + spineAt(y) - center - behind(y));
                    };
                    // The oldest first; every other place of the trail.
                    for (std::size_t entry = plume.mTrail.size() - 1; entry-- > 1;)
                    {
                        const std::uint32_t number = plume.mShed - static_cast<std::uint32_t>(entry);
                        const double age = (entry + plume.mTrailed) * Plume::trailStep, y = age / life;
                        if (number % 2 != 0 || y >= 0.98 || drawn == puffs)
                            continue;
                        const osg::Vec3d middle = puffAt(entry, y);
                        const double broad = 1 + 0.23 * heads * y, reach = 1.6 * broad * half * scale;
                        // Drawn out towards its neighbours when they are far apart.
                        const double apart = Plume::trailStep / life;
                        osg::Vec3d way = puffAt(entry + 1, y + apart) - puffAt(entry - 1, std::max(y - apart, 0.0));
                        osg::Vec3d facing = -middle;
                        if (facing.normalize() <= 0)
                            continue;
                        way -= facing * (way * facing);
                        const double gap = way.normalize();
                        if (gap < 1e-3)
                            way = right;
                        osg::Vec3d side = way ^ facing;
                        side.normalize();
                        const double length = reach + 0.6 * gap;
                        // The same smoke, however many of them lie over one another.
                        const double share = std::min(gap / (0.8 * reach), 1.0) * reach / length;
                        const double clear = std::clamp((middle.length() / length - 1.2) / 1.5, 0.0, 1.0);
                        const std::array corners{ middle - side * reach - way * length, middle + side * reach - way * length,
                            middle + side * reach + way * length, middle - side * reach + way * length };
                        constexpr std::array<std::array<float, 2>, 4> uv{ { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } } };
                        for (unsigned j = 0; j < 4; ++j)
                        {
                            auto& vertex = vertices[(rows + drawn) * 4 + j];
                            packVertex(vertex, corners[j]);
                            vertex.mUV = uv[j];
                            vertex.mColor = packed;
                            vertex.mAlpha = static_cast<float>(alive * strewn * share * clear);
                            vertex.mMaskUV = { dense, static_cast<float>(heads) };
                            vertex.mUV2 = { static_cast<float>(half * scale), static_cast<float>(-1.6 * broad) };
                            // From 3 up: a level cut that keeps its own pattern, which only
                            // turns over slowly (smokeSlice).
                            vertex.mNormal = { static_cast<float>(std::log(broad) / 0.23 * 1.1 - 0.35 * age),
                                own + 3.7f * static_cast<float>(number / 2 % 61), static_cast<float>(3 + y) };
                        }
                        ++drawn;
                    }
                }
                if (level <= 0 || strewn >= 1)
                    return (rows + drawn) * 6;
                const osg::Vec3d u = osg::Matrixd::transform3x3(sideOn, viewFromModel) / scale;
                osg::Vec3d v = along ^ u;
                v.normalize();
                const osg::Vec3d flat = v ^ along;
                for (unsigned cut = 0; cut < smokeCuts; ++cut)
                {
                    // The furthest first.
                    const double y = ((along * toEye > 0 ? cut : smokeCuts - 1 - cut) + 0.5) / smokeCuts;
                    const osg::Vec3d middle = spineAt(y);
                    const double broad = 1 + 0.23 * heads * y, reach = 1.6 * broad * half * scale;
                    const std::array corners{ middle - flat * reach - v * reach, middle + flat * reach - v * reach,
                        middle + flat * reach + v * reach, middle - flat * reach + v * reach };
                    constexpr std::array<std::array<float, 2>, 4> uv{ { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } } };
                    // Not one that fills the view.
                    const double clear = std::clamp(middle.length() / reach - 1.3, 0.0, 1.0);
                    const double shows = cutAt(y) * clear;
                    if (shows <= 0)
                        continue;
                    for (unsigned j = 0; j < 4; ++j)
                    {
                        auto& vertex = vertices[(rows + drawn) * 4 + j];
                        packVertex(vertex, corners[j]);
                        vertex.mUV = uv[j];
                        vertex.mColor = packed;
                        vertex.mAlpha = static_cast<float>(alive * before * (1 - strewn) * shows);
                        vertex.mMaskUV = { dense, static_cast<float>(heads) };
                        vertex.mUV2 = { static_cast<float>(half * scale), static_cast<float>(-1.6 * broad) };
                        // From 1 up: a level cut at that height (plumeSmoke).
                        vertex.mNormal = { static_cast<float>(plume.mCutPhase), own, static_cast<float>(1 + y) };
                    }
                    ++drawn;
                }
                return (rows + drawn) * 6;
            }
            const unsigned parts = held ? bends : 1;
            // Along the ground towards the viewer.
            osg::Vec3d nearer = toEye - axis * (toEye * axis);
            if (nearer.normalize() < 1e-3)
                nearer = toEye;
            for (unsigned layer = candle ? tallest : 0; layer < (candle ? tallest + 1 : layers); ++layer)
            {
                // From the back to the front, the tallest in the middle. Each
                // stands at a place of its own in the hearth: on one line they
                // would show from above as the curtain that they are.
                static constexpr std::array<double, layers> aside{ 0.3, -0.36, 0.05, 0.38, -0.27 },
                    depth{ -0.6, -0.32, 0, 0.32, 0.6 }, high{ 0.74, 0.84, 1, 0.72, 0.58 },
                    wide{ 0.72, 0.7, 0.9, 0.68, 0.64 };
                const double w = (candle ? 0.3 * tall : half * wide[layer] * 1.9) * scale, h = shown * high[layer] * scale;
                const double strength = candle ? 1 : 0.82; // Five shine as three did.
                // Wide fires on the ground, not torches: only the middle one goes down into the wood.
                const double hearth = candle || held ? 0 : std::clamp((size - 15) / 20, 0.0, 1.0);
                const double sunk = 0.22 - (layer == tallest ? 0.0 : 0.16 * hearth);
                const osg::Vec3d foot = center + right * (candle ? 0.0 : aside[layer] * half * scale)
                    + nearer * (candle ? 0.0 : depth[layer] * half * scale) + toEye * ((candle ? 0.25 : 0.1) * half * scale) - axis * ((sunk * size + (candle ? 0.35 * above * shown : 0.0)) * scale)
                    + toEye * (candle ? 0.55 * above * tall * scale : 0.0);
                // Bent back, it keeps its length.
                const auto place = [&](double y) {
                    const osg::Vec3d off = behind(y);
                    const double leans = held && y > 0 ? off.length() / (1.15 * y * tall * scale) : 0;
                    return osg::Vec3d(foot + axis * (h * y * (1 - 0.45 * leans)) + off * high[layer]);
                };
                for (unsigned j = 0; j < 4 * parts; ++j)
                {
                    const unsigned part = j / 4, corner = j % 4;
                    const double x = corner == 1 || corner == 2 ? 1 : 0;
                    const double y = static_cast<double>(part + (corner >= 2 ? 1 : 0)) / parts;
                    auto& vertex = vertices[(candle ? 0 : layer) * parts * 4 + j];
                    packVertex(vertex, place(y) + right * ((2 * x - 1) * w));
                    vertex.mUV = { static_cast<float>(x), static_cast<float>(y) };
                    vertex.mColor = packed;
                    vertex.mAlpha = static_cast<float>(alive * strength * (candle ? 1 : 1 - above));
                    vertex.mMaskUV = { 0.13f + 0.18f * layer, 0.5f };
                    vertex.mUV2 = { static_cast<float>(w), static_cast<float>(-h / w) };
                    vertex.mNormal = { static_cast<float>(plume.mPhase / wide[layer]), own + 2 + 7.3f * layer,
                        candle ? 1.f : static_cast<float>(0.4 * hearth) };
                }
            }
            if (candle && plume.mThread)
            {
                // Wisps of smoke above it (candleSmoke), which go straight up in still air and are lost once
                // the candle is carried off, seen from straight above, or from afar.
                double carried = 0;
                if (held)
                    for (const auto& place : plume.mTrail)
                        carried = std::max(carried, (place - now).length());
                const double away = center.length() / scale;
                const double shows = (1 - above) * std::clamp((900 - away) / 400, 0.0, 1.0)
                    * std::clamp((away - 6) / 14, 0.0, 1.0) * std::clamp((8 - carried) / 6, 0.0, 1.0);
                if (shows > 0.01)
                {
                    const double high = 11 * size, w = high / 3.4 * scale;
                    osg::Vec3d top = along + plume.mWind * 0.5;
                    top.normalize();
                    // Behind the flame, from its tip.
                    const osg::Vec3d tip = center + along * (0.45 * tall * scale) - toEye * (0.3 * half * scale);
                    osg::Vec3d across = top ^ toEye;
                    if (across.normalize() < 1e-3)
                        across = right;
                    const std::size_t flame = parts * 4;
                    // First of the two: the flame lies over it.
                    std::copy_backward(vertices.begin(), vertices.begin() + flame, vertices.begin() + flame + 4);
                    for (unsigned j = 0; j < 4; ++j)
                    {
                        const double x = j == 1 || j == 2 ? 1 : 0, y = j >= 2 ? 1 : 0;
                        auto& vertex = vertices[j];
                        packVertex(vertex, tip + top * (y * high * scale) + across * ((2 * x - 1) * w));
                        vertex.mUV = { static_cast<float>(x), static_cast<float>(y) };
                        vertex.mColor = packed;
                        vertex.mAlpha = static_cast<float>(alive * shows);
                        vertex.mMaskUV = { 0.5f, 0.5f };
                        vertex.mUV2 = { static_cast<float>(w), static_cast<float>(-high * scale / w) };
                        vertex.mNormal = { static_cast<float>(plume.mPhase), own, 0.8f };
                    }
                    return (parts + 1) * 6;
                }
            }
            if (candle || above <= 0)
                return (candle ? 1 : layers) * parts * 6;
            // Looking down into it: level cuts at several heights that stay
            // where they are as the viewer moves. Alone when straight above.
            const unsigned first = above < 1 ? layers * parts : 0;
            const osg::Vec3d across = up ^ sideOn;
            for (unsigned cut = 0; cut < cuts; ++cut)
            {
                // The furthest first.
                const double y = ((along * toEye > 0 ? cut : cuts - 1 - cut) + 0.3) / cuts;
                const osg::Vec3d middle = center + along * ((y * tall - 0.05 * size) * scale) + behind(y);
                osg::Vec3d u = osg::Matrixd::transform3x3(sideOn, viewFromModel) * (1.7 * 1.1 * half);
                osg::Vec3d v = osg::Matrixd::transform3x3(across, viewFromModel) * (1.7 * 1.1 * half);
                if (held)
                {
                    v = along ^ u;
                    v.normalize();
                    v *= 1.7 * 1.1 * half * scale;
                    u = v ^ along;
                }
                const std::array corners{ middle - u - v, middle + u - v, middle + u + v, middle - u + v };
                constexpr std::array<std::array<float, 2>, 4> uv{ { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } } };
                for (unsigned j = 0; j < 4; ++j)
                {
                    auto& vertex = vertices[(first + cut) * 4 + j];
                    packVertex(vertex, corners[j]);
                    vertex.mUV = uv[j];
                    vertex.mColor = packed;
                    vertex.mAlpha = static_cast<float>(alive * above);
                    vertex.mMaskUV = { 0.5f, static_cast<float>(y) };
                    vertex.mUV2 = { static_cast<float>(half * scale), static_cast<float>(-tall / half) };
                    // 3: a level cut (hearthFire).
                    vertex.mNormal = { static_cast<float>(plume.mCutPhase), own + 2, 3 };
                }
            }
            return (first + cuts) * 6;
        }

        // A stream of glowing vapour along the way that the living particles
        // take: puffs that leave the vent one after another, cut through one
        // pattern that streams with them, so that they show as one jet.
        std::uint32_t importFume(const osgParticle::ParticleSystem& source, const osg::Matrixd& viewFromModel,
            const std::vector<int>& order, double size, Plume& plume, double time, std::vector<Render::Vertex>& vertices)
        {
            const auto* nif = dynamic_cast<const NifOsg::ParticleSystem*>(&source);
            const osg::Matrix* emitter = nif ? nif->followEmitter() : nullptr;
            constexpr int puffs = 18;
            if (!emitter || vertices.size() < puffs * 4)
                return 0;
            const osg::Vec3d vent(emitter->getTrans());
            // Where each is and how fast it moves tell together how it left and
            // what has pulled at it since.
            osg::Vec3d pull, leaves;
            double weights = 0, life = 0, youngest = 1;
            int count = 0;
            for (int index : order)
            {
                const auto& particle = *source.getParticle(index);
                const double age = particle.getAge();
                if (particle.getLifeTime() <= 0)
                    continue;
                const double part = 0.5 * age * age;
                pull += (osg::Vec3d(particle.getVelocity()) * age - (osg::Vec3d(particle.getPosition()) - vent)) * part;
                weights += part * part;
                life += particle.getLifeTime();
                youngest = std::min(youngest, age / particle.getLifeTime());
                ++count;
            }
            if (count == 0)
                return 0;
            life /= count;
            pull = weights > 1e-6 ? pull / weights : osg::Vec3d();
            for (int index : order)
            {
                const auto& particle = *source.getParticle(index);
                if (particle.getLifeTime() > 0)
                    leaves += osg::Vec3d(particle.getVelocity()) - pull * particle.getAge();
            }
            leaves /= count;
            if (!leaves.valid() || !pull.valid() || !vent.valid())
                return 0;
            // Settles on their mean, or it would swing with every one of them.
            const double step = plume.mTime < 0 ? 0 : std::clamp(time - plume.mTime, 0.0, 0.1);
            plume.mSettled = plume.mBurning ? plume.mSettled + step : 0;
            const double eased = plume.mBurning ? 1 - std::exp(-step / (0.4 + plume.mSettled)) : 1;
            // The game's particles rush out. The vapour goes their way, but
            // lazily: all of it runs by a slower clock, so its shape stays.
            constexpr double pacing = 0.2;
            time *= pacing;
            const bool fresh = !plume.mBurning || plume.mLife <= 0;
            plume.mWay += (leaves - plume.mWay) * eased;
            plume.mDrift += (pull - plume.mDrift) * eased;
            plume.mBase = vent;
            plume.mBurning = true;
            // Of a small lamp all four lie over one another.
            const double lively
                = std::clamp((0.95 - youngest) / 0.4, 0.0, 1.0) * (0.2 + 0.8 * std::clamp((size - 15) / 20, 0.0, 1.0));

            plume.mAlive = fresh ? lively : plume.mAlive + (lively - plume.mAlive) * (1 - std::exp(-4 * step));
            const double alive = plume.mAlive;
            // Particles don't all live equally long, so their mean changes as
            // they come and go. The puffs are counted on from where they were,
            // or that would throw all of them back and forth.
            plume.mLife = fresh ? life : plume.mLife + (life - plume.mLife) * eased;
            plume.mWidth = fresh ? size : plume.mWidth + (size - plume.mWidth) * eased;
            life = plume.mLife * 1.15;
            size = plume.mWidth;
            const double interval = life / puffs;
            const osg::Vec3d whole = plume.mWay * life + plume.mDrift * (0.5 * life * life);
            const double narrow = 0.3 * std::min(size, 60.0), pace = whole.length() / life;
            plume.mHeight = whole.length();
            plume.mHalf = 2 * narrow;
            const osg::Matrixd viewFromWorld = osg::Matrixd::inverse(plume.mWorldFromModel) * viewFromModel;
            const double scale = osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), viewFromModel).length();
            if (!viewFromWorld.valid() || scale <= 0)
                return 0;
            const std::uint32_t kind = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&source) >> 5) % 509;
            const double own = kind * 0.73;
            plume.mPuffs = fresh ? own : plume.mPuffs + step * pacing / interval;
            const auto newest = static_cast<std::int64_t>(std::floor(plume.mPuffs));
            osg::Vec3d way = whole;
            if (way.normalize() < 1e-6)
                way = osg::Vec3d(0, 0, 1);
            osg::Vec3d side = way ^ (std::abs(way.z()) < 0.9 ? osg::Vec3d(0, 0, 1) : osg::Vec3d(1, 0, 0));
            side.normalize();
            const osg::Vec3d across = side ^ way;
            const osg::Vec3d streams
                = osg::Matrixd::transform3x3(way, plume.mWorldFromModel) * (0.55 * pace / narrow / scale);
            // Summed up, for the same reason.
            plume.mStreamed = fresh ? osg::Vec3d() : plume.mStreamed + streams * (step * pacing);
            std::uint32_t drawn = 0;
            // The oldest first, always: they never change places.
            for (int i = puffs - 1; i >= 0; --i)
            {
                const std::int64_t number = newest - i;
                const double age = (plume.mPuffs - number) * interval, part = age / life, born = time - age;
                if (part >= 1)
                    continue;
                // It wavers, those before and after it nearly alike.
                const double off = 0.55 * narrow * part;
                const osg::Vec3d at = vent + plume.mWay * age + plume.mDrift * (0.5 * age * age)
                    + side * (off * (std::sin(2.3 * born + own) + 0.6 * std::sin(5.1 * born + 2 * own)))
                    + across * (off * (std::cos(1.9 * born + 2 * own) + 0.6 * std::sin(4.3 * born + own)));
                const osg::Vec3d center = at * viewFromModel;
                const double reach = narrow * (1.15 + 2.1 * std::pow(part, 0.8)) * scale, away = center.length();
                if (!center.valid() || away < 1e-3)
                    continue;
                const double clear = std::clamp((away / reach - 0.5) / 1.3, 0.0, 1.0), begun = std::min(part / 0.06, 1.0);
                const double shown = alive * clear * clear * (3 - 2 * clear) * begun;
                if (shown <= 0.004)
                    continue;
                const osg::Vec3d facing = center / -away;
                osg::Vec3d right = osg::Vec3d(0, 1, 0) ^ facing;
                if (right.normalize() < 1e-3)
                    right = osg::Vec3d(1, 0, 0);
                const osg::Vec3d up = facing ^ right;
                const osg::Vec3d place = streams * age - plume.mStreamed
                    + osg::Vec3d(kind % 61, kind % 53, kind % 47);
                constexpr std::array<std::array<float, 2>, 4> uv{ { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } } };
                for (unsigned j = 0; j < 4; ++j)
                {
                    const osg::Vec3d corner = right * (uv[j][0] * 2 - 1) + up * (uv[j][1] * 2 - 1);
                    const osg::Vec3d here = center + corner * reach;
                    const osg::Vec3d pattern = osg::Matrixd::transform3x3(viewFromWorld, corner) + place;
                    auto& vertex = vertices[drawn * 4 + j];
                    vertex.mPosition
                        = { static_cast<float>(here.x()), static_cast<float>(here.y()), static_cast<float>(here.z()) };
                    vertex.mUV = uv[j];
                    vertex.mColor = { 255, 255, 255, 255 };
                    vertex.mAlpha = static_cast<float>(shown);
                    vertex.mMaskUV = { static_cast<float>(own - std::floor(own)), static_cast<float>(part) };
                    // -2000: glowing vapour (magicFume).
                    vertex.mUV2 = { static_cast<float>(reach), -2000 };
                    vertex.mNormal = { static_cast<float>(pattern.x()), static_cast<float>(pattern.y()),
                        static_cast<float>(pattern.z()) };
                }
                ++drawn;
            }
            return drawn * 6;
        }
    }

    namespace
    {
        // The pictures of sparks hold a dozen or more each, frozen in their
        // places: one flat sheet that turns and drifts. Here every particle
        // lets go of a few embers that fly each a way of its own.
        constexpr unsigned embersEach = 4;
        // The most a whole fire or plume takes.
        constexpr unsigned wholeQuads = 48; // Fires: 5 * 6 + 6, smoke: 16 + 9 + 22.

        std::uint32_t importEmbers(const osgParticle::ParticleSystem& source, const osg::Matrixd& viewFromModel,
            const std::vector<int>& order, double time, std::vector<Render::Vertex>& vertices)
        {
            const auto axis = [&](const osg::Vec3d& value) { return osg::Matrixd::transform3x3(value, viewFromModel); };
            std::uint32_t count = 0;
            for (int index : order)
            {
                const auto& particle = *source.getParticle(index);
                const osg::Vec3d velocity = particle.getVelocity();
                const double speed = velocity.length(), life = particle.getLifeTime(), size = particle.getCurrentSize();
                if (life <= 0 || !(speed > 1e-6) || !(size > 0) || !particle.getCurrentColor().valid())
                    continue;
                const osg::Vec3d along = velocity / speed;
                osg::Vec3d side = along ^ (std::abs(along.z()) < 0.9 ? osg::Vec3d(0, 0, 1) : osg::Vec3d(1, 0, 0));
                side.normalize();
                const osg::Vec3d across = side ^ along;
                const double age = particle.getAge(), part = std::clamp(age / life, 0.0, 1.0);
                for (unsigned each = 0; each < embersEach; ++each)
                {
                    const auto random = [&](std::uint32_t salt) {
                        std::uint32_t h = (static_cast<std::uint32_t>(index) * embersEach + each) * 2654435761u + salt * 0x9e3779b1u;
                        h = (h ^ (h >> 15)) * 0x85ebca6bu;
                        h ^= h >> 13;
                        return (h & 0xffff) / 65536.0;
                    };
                    const double own = random(1), turn = random(2) * 2 * osg::PI, starts = 0.3 * random(8);
                    // One after another, not all at once.
                    const double lasts = (1 - starts) * (0.7 + 0.3 * random(3));
                    const double burnt = (part - starts) / lasts, since = age - starts * life;
                    if (burnt <= 0 || burnt >= 1)
                        continue;
                    // Wide bends of the draught all share, loops of their
                    // own on top; wilder the higher they are.
                    const double pace = 2.2 + 2.4 * own;
                    const double from = random(4) - 0.5, off = random(5) - 0.5, climb = 0.75 + 0.8 * random(6);
                    const auto place = [&](double earlier) {
                        const double then = std::max(0.0, since - earlier), now = time - earlier;
                        const double risen = speed * then;
                        const double x = 0.55 * std::sin(1.3 * now + risen * 0.03) + 0.7 * std::sin(pace * then + turn)
                            + 0.3 * std::sin(2.7 * pace * then + 2 * turn);
                        const double y = 0.55 * std::cos(1.1 * now + risen * 0.027)
                            + 0.7 * std::cos(0.83 * pace * then + 3 * turn)
                            + 0.3 * std::sin(2.3 * pace * then + 5 * turn);
                        const double reach = 0.42 * risen * (0.6 + 0.8 * own);
                        // Gusts lift them and let them hang.
                        const double lift = 0.12 * risen * std::sin(1.7 * pace * then + 4 * turn);
                        return side * (from * size + x * reach) + across * (off * size + y * reach)
                            + along * (risen * climb + lift - speed * (age - earlier));
                    };
                    const osg::Vec3d here = place(0);
                    constexpr double blink = 0.04;
                    const osg::Vec3d center = (osg::Vec3d(particle.getPosition()) + here) * viewFromModel;
                    // A streak the way it flies, as an eye or a camera sees it.
                    osg::Vec3d flight = axis((here - place(blink)) / blink + velocity);
                    flight.z() = 0;
                    const double scale = axis(side).length();
                    const double thick = std::min(1.1, 0.18 * size) * (0.45 + 0.9 * random(7) * random(7)) * scale;
                    // Never thinner than can be seen without flickering.
                    const double wide = std::max(thick, -center.z() * 0.0014);
                    const double trail = std::clamp(2 * flight.length() * blink, wide * (0.6 + own), wide * 11);
                    if (!center.valid() || flight.normalize() <= 0)
                        continue;
                    const osg::Vec3d right = osg::Vec3d(flight.y(), -flight.x(), 0) * (1.6 * wide);
                    const osg::Vec3d head = center + flight * wide, tail = center - flight * (trail + wide);
                    const std::array corners{ tail - right, tail + right, head + right, head - right };
                    constexpr std::array<std::array<float, 2>, 4> uv{ { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } } };
                    // From bright yellow through orange to dull red, each
                    // flickering as air reaches it.
                    const double heat = (1 - 0.7 * burnt) * (0.78 + 0.22 * std::sin(17 * since + 9 * turn));
                    const std::array<double, 4> glow{ heat, heat * (0.62 - 0.45 * burnt), heat * 0.2 * (1 - burnt), 1 };
                    std::array<std::uint8_t, 4> packed;
                    for (unsigned channel = 0; channel < 4; ++channel)
                        packed[channel] = static_cast<std::uint8_t>(std::clamp(glow[channel], 0.0, 1.0) * 255 + .5);
                    const auto fade = [](double x) {
                        x = std::clamp(x, 0.0, 1.0);
                        return x * x * (3 - 2 * x);
                    };
                    const double shown = fade(burnt / 0.25) * fade((1 - burnt) / 0.6) * std::min(1.0, thick / wide + 0.25);
                    for (unsigned j = 0; j < 4; ++j)
                    {
                        auto& vertex = vertices[count * 4 + j];
                        vertex.mPosition = { static_cast<float>(corners[j].x()), static_cast<float>(corners[j].y()),
                            static_cast<float>(corners[j].z()) };
                        vertex.mUV = uv[j];
                        vertex.mColor = packed;
                        vertex.mAlpha = static_cast<float>(shown);
                        vertex.mMaskUV = { static_cast<float>(own), static_cast<float>(burnt) };
                        // 2: an ember (hearthFire).
                        vertex.mUV2 = { static_cast<float>(wide), -static_cast<float>((trail + 2 * wide) / wide) };
                        vertex.mNormal = { 0, static_cast<float>(own), 2 };
                    }
                    ++count;
                }
            }
            return count * 6;
        }

        std::uint32_t importBody(const osgParticle::ParticleSystem& source, const osg::Matrixd& viewFromModel,
            const std::vector<int>& order, const Plume& plume, double time, std::vector<Render::Vertex>& vertices)
        {
            using Body = Plume::Body;
            const double scale = osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), viewFromModel).length();
            std::uint32_t count = 0;
            for (int index : order)
            {
                const auto& particle = *source.getParticle(index);
                const auto color = particle.getCurrentColor();
                const double life = particle.getLifeTime(), age = particle.getAge();
                if (life <= 0 || !color.valid())
                    continue;
                const auto random = [&](std::uint32_t salt) {
                    std::uint32_t h = static_cast<std::uint32_t>(index) * 2654435761u + salt * 0x9e3779b1u;
                    h = (h ^ (h >> 15)) * 0x85ebca6bu;
                    h ^= h >> 13;
                    return (h & 0xffff) / 65536.0;
                };
                const double own = random(1), pick = random(2);
                // Those of the game leave the bones; these the skin.
                osg::Vec3d out(random(3) - 0.5, random(4) - 0.5, random(5) - 0.5);
                out.normalize();
                osg::Vec3d center = osg::Vec3d(particle.getPosition()) * viewFromModel;
                osg::Vec3d right, up;
                double shown = 0, part = 0, risen = 0;
                float code = 0, length = 1;
                std::array<double, 3> tint{ color.r(), color.g(), color.b() };
                if (plume.mBody == Body::Fire && pick < 0.1)
                {
                    // A few embers.
                    part = age / life;
                    const double sway = 9 * part * std::sin(4 * age + 40 * own);
                    center += (plume.mUp * (34 * age * (0.6 + own)) + osg::Vec3d(sway, 0, 0) + out * 6) * scale;
                    const double wide = std::max(0.42 * (0.6 + own) * scale, -center.z() * 0.001);
                    right = osg::Vec3d(1.6 * wide, 0, 0);
                    up = osg::Vec3d(0, 2.2 * wide, 0);
                    shown = std::min(1.0, part * 10) * std::min(1.0, (1 - part) * 3);
                    tint = { 1 - 0.6 * part, 0.55 - 0.4 * part, 0.14 * (1 - part) };
                    code = 2;
                    length = 4.4f;
                    right.normalize();
                    right *= 1.6 * wide;
                }
                else if (plume.mBody == Body::Fire)
                {
                    // Licks that are gone before the body has left them behind.
                    const double lasts = 0.17 + 0.16 * random(6);
                    if (age >= lasts)
                        continue;
                    part = age / lasts;
                    const double swell = std::sin(osg::PI * std::pow(part, 0.6));
                    const double half = (3.6 + 3.4 * random(7)) * (0.55 + 0.45 * swell);
                    const double tall = half * (2.6 + 2.2 * random(8)) * (0.45 + 0.55 * swell);
                    center += (out * 5 + plume.mUp * (6 * part)) * scale;
                    osg::Vec3d toEye = -center;
                    toEye.normalize();
                    right = plume.mUp ^ toEye;
                    // From above they are short, but still there.
                    if (right.normalize() < 0.2)
                        right = osg::Vec3d(1, 0, 0);
                    up = toEye ^ right;
                    up = up * 0.35 + plume.mUp * 0.65;
                    center += up * (0.4 * tall * scale);
                    right *= half * scale;
                    up *= 0.5 * tall * scale;
                    shown = 0.85 * swell;
                    risen = 5.2 * time * (0.85 + 0.3 * own) + 50 * own;
                    length = static_cast<float>(tall / half);
                }
                else if (plume.mBody == Body::Frost)
                {
                    if (pick > 0.38)
                        continue;
                    // Heavier than air: off the limbs and down.
                    part = age / life;
                    const double half = (5 + 5 * random(6)) * (0.6 + 1.1 * part);
                    center += (out * (6 + 7 * part) - plume.mUp * (6 * part + 26 * part * part)) * scale;
                    right = osg::Vec3d(1.35 * half * scale, 0, 0);
                    up = osg::Vec3d(0, half * scale, 0);
                    shown = 0.6 * std::min(1.0, part * 4) * (1 - part);
                }
                else
                {
                    // Each jumps once, for a moment.
                    const double lasts = 0.1 + 0.13 * random(6), from = random(7) * std::max(0.0, life - lasts);
                    if (age < from || age >= from + lasts)
                        continue;
                    part = (age - from) / lasts;
                    const double turn = 2 * osg::PI * random(8), half = (7 + 9 * random(9)) * scale;
                    center += out * (13 * scale);
                    right = osg::Vec3d(std::cos(turn), std::sin(turn), 0) * half;
                    up = osg::Vec3d(-std::sin(turn), std::cos(turn), 0) * (0.5 * half);
                    shown = 1 - 0.6 * part;
                }
                if (!center.valid() || shown <= 0.01)
                    continue;
                const std::array corners{ center - right - up, center + right - up, center + right + up,
                    center - right + up };
                constexpr std::array<std::array<float, 2>, 4> uv{ { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } } };
                std::array<std::uint8_t, 4> packed{ 0, 0, 0, 255 };
                for (unsigned channel = 0; channel < 3; ++channel)
                    packed[channel] = static_cast<std::uint8_t>(std::clamp(tint[channel], 0.0, 1.0) * 255 + .5);
                for (unsigned j = 0; j < 4; ++j)
                {
                    auto& vertex = vertices[count * 4 + j];
                    vertex.mPosition = { static_cast<float>(corners[j].x()), static_cast<float>(corners[j].y()),
                        static_cast<float>(corners[j].z()) };
                    vertex.mUV = uv[j];
                    vertex.mColor = packed;
                    vertex.mAlpha = static_cast<float>(shown);
                    vertex.mMaskUV = { static_cast<float>(own), static_cast<float>(part) };
                    // Negative: the shader's sign for these.
                    vertex.mUV2 = { static_cast<float>(right.length()), -length };
                    vertex.mNormal = { static_cast<float>(std::fmod(risen, 4096.0)), static_cast<float>(own * 37), code };
                }
                ++count;
            }
            return count * 6;
        }
    }

    std::uint32_t importParticles(const osgParticle::ParticleSystem& source, const osg::Matrixd& viewFromModel,
        std::vector<Render::Vertex>& vertices, std::vector<std::uint32_t>& indices, ParticleOrder& scratch,
        Plume* plume, double time)
    {
        const auto beforeLock = std::chrono::steady_clock::now();
        osgParticle::ParticleSystem::ScopedReadLock lock(*source.getReadWriteMutex());
        scratch.mLockWaitMs
            = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - beforeLock).count();
        auto& order = scratch.mIndices;
        auto& centers = scratch.mCenters;
        order.clear();
        if (source.areAllParticlesDead())
            return 0;
        order.reserve(source.numParticles());
        centers.resize(source.numParticles());
        const int detail = std::max(1, source.getLevelOfDetail());
        for (int i = 0; i < source.numParticles(); i += detail)
            if (source.getParticle(i)->isAlive())
            {
                const auto center = centers[i] = source.getParticle(i)->getPosition() * viewFromModel;
                if (center.valid()
                    && (source.getSortMode() == osgParticle::ParticleSystem::NO_SORT
                        || source.getVisibilityDistance() <= 0
                        || (-center.z() >= 0 && -center.z() <= source.getVisibilityDistance())))
                    order.push_back(i);
            }
        if (order.size() > std::numeric_limits<std::uint32_t>::max() / 6)
            throw std::length_error("Too many visible particles");
        // Vents blow out puffs as large as a house: those grow less, and fewer
        // of them do.
        double freshSize = 1, growth = 1;
        bool half = false;
        if (plume)
        {
            const auto& sizes = source.getDefaultParticleTemplate().getSizeRange();
            freshSize = std::max(1e-3, static_cast<double>(std::max(sizes.minimum, sizes.maximum)));
            growth = std::clamp(40 / freshSize, 0.3, 1.0);
            half = plume->mGrow && freshSize > 60;
        }
        std::size_t capacity = vertices.size() / 4;
        const std::size_t quads = !plume ? order.size()
            : plume->mEmbers ? order.size() * embersEach
                             : std::max<std::size_t>(order.size(), wholeQuads);
        if (quads > capacity)
        {
            capacity = std::max(quads, std::max(std::size_t{ 16 }, capacity * 2));
            capacity = std::min(capacity, std::size_t(std::numeric_limits<std::uint32_t>::max() / 6));
            vertices.resize(capacity * 4);
            indices.resize(capacity * 6);
            constexpr std::array<unsigned, 6> triangle{ 0, 1, 2, 0, 2, 3 };
            for (std::size_t i = 0; i < capacity; ++i)
                for (unsigned j = 0; j < triangle.size(); ++j)
                    indices[i * 6 + j] = static_cast<std::uint32_t>(i * 4 + triangle[j]);
        }
        if (plume && plume->mBody != Plume::Body::None)
            return importBody(source, viewFromModel, order, *plume, time, vertices);
        if (plume && plume->mEmbers)
            return importEmbers(source, viewFromModel, order, time, vertices);
        if (plume && plume->mFume)
        {
            const auto whole = importFume(source, viewFromModel, order, freshSize, *plume, time, vertices);
            plume->mTime = time;
            return whole;
        }
        if (plume && (plume->mFire || (plume->mGrow && freshSize > 6)))
            if (const auto whole = importFire(source, viewFromModel, order, freshSize, *plume, time, vertices))
            {
                plume->mTime = time;
                return whole;
            }
        const bool grow = plume && plume->mGrow;
        if (grow)
        {
            if (half)
                std::erase_if(order, [](int index) { return index % 2 == 1; });
            for (int index : order)
            {
                const auto& particle = *source.getParticle(index);
                if (particle.getLifeTime() <= 0)
                    continue;
                const double part = std::clamp(particle.getAge() / particle.getLifeTime(), 0.0, 1.0);
                const osg::Vec3d way = osg::Matrixd::transform3x3(osg::Vec3d(particle.getVelocity()), viewFromModel);
                const double speed = way.length();
                if (speed < 1e-6)
                    continue;
                const osg::Vec3d along = way / speed;
                osg::Vec3d side = along ^ (std::abs(along.z()) < 0.9 ? osg::Vec3d(0, 0, 1) : osg::Vec3d(1, 0, 0));
                side.normalize();
                const osg::Vec3d across = side ^ along;
                // Each keeps a way of its own out of the middle, so the
                // plume opens like a fan; all sway and lean together.
                const std::uint32_t hash = static_cast<std::uint32_t>(index) * 2654435761u;
                const double turn = (hash >> 16) / 65536.0 * 2 * osg::PI;
                const double out = std::sqrt((hash & 0xffff) / 65536.0);
                const double full = speed * particle.getLifeTime();
                const double further = 0.8 * growth * part * std::sqrt(part);
                const double risen = full * (part + further);
                const double fan = 0.34 * risen * part * out;
                const double sway = 0.09 * risen * part;
                centers[index] += along * (full * further)
                    + side * (fan * std::cos(turn) + sway * std::sin(0.7 * time - 2.5 * part))
                    + across * (fan * std::sin(turn) + sway * std::sin(0.53 * time - 2.1 * part + 1.3))
                    + plume->mWind * (risen * part * 0.9);
            }
        }
        const auto sortMode = grow ? osgParticle::ParticleSystem::SORT_BACK_TO_FRONT : source.getSortMode();
        if (sortMode != osgParticle::ParticleSystem::NO_SORT)
            std::sort(order.begin(), order.end(), [&](int a, int b) {
                const auto zA = centers[a].z();
                const auto zB = centers[b].z();
                // The original input order is ascending particle index, so
                // this tie break preserves stable ordering without sort's
                // temporary heap buffer.
                if (zA == zB)
                    return a < b;
                return sortMode == osgParticle::ParticleSystem::SORT_BACK_TO_FRONT ? zA < zB : zA > zB;
            });
        const bool localScale
            = source.getParticleScaleReferenceFrame() == osgParticle::ParticleSystem::LOCAL_COORDINATES;
        const auto axis = [&](const osg::Vec3& value) { return osg::Matrixd::transform3x3(value, viewFromModel); };
        const bool billboard = source.getParticleAlignment() == osgParticle::ParticleSystem::BILLBOARD;
        osg::Vec3d baseX(source.getAlignVectorX()), baseY(source.getAlignVectorY());
        if (billboard)
        {
            const double lengthX2 = osg::Matrixd::transform3x3(viewFromModel, baseX).length2();
            const double lengthY2 = osg::Matrixd::transform3x3(viewFromModel, baseY).length2();
            if (lengthX2 < 1e-20 || lengthY2 < 1e-20)
                return 0;
            baseX /= localScale ? std::sqrt(lengthX2) : lengthX2;
            baseY /= localScale ? std::sqrt(lengthY2) : lengthY2;
        }
        const auto viewAxis = [&](const osg::Vec3d& value) {
            return osg::Matrixd::transform3x3(
                billboard ? osg::Matrixd::transform3x3(viewFromModel, value) : value, viewFromModel);
        };
        const auto unrotatedRight = viewAxis(baseX), unrotatedUp = viewAxis(baseY);
        osg::Matrixd modelFromView;
        if (plume)
        {
            modelFromView = osg::Matrixd::inverse(viewFromModel);
            freshSize = std::min(freshSize, 45.0);
            osg::Vec3d mean;
            for (int index : order)
                mean += source.getParticle(index)->getVelocity();
            if (!order.empty())
                mean /= static_cast<double>(order.size());
            // Summed up over time: the mean changes as puffs come and go.
            if (plume->mTime >= 0 && mean.valid())
                plume->mRisen += mean * (0.85 * std::clamp(time - plume->mTime, 0.0, 0.1));
        }
        if (plume)
            plume->mTime = time;
        std::uint32_t count = 0;
        const float detailScale = std::sqrt(static_cast<float>(detail));
        for (int index : order)
        {
            const auto& particle = *source.getParticle(index);
            auto center = centers[index];
            const float size = particle.getCurrentSize() * detailScale;
            const auto color = particle.getCurrentColor();
            if (!center.valid() || !std::isfinite(size) || size <= 0 || !color.valid()
                || !std::isfinite(particle.getCurrentAlpha()) || !particle.getAngle().valid())
                continue;
            const auto angle = particle.getAngle();
            osg::Quat rotation;
            const bool rotated = angle.x() != 0 || angle.y() != 0 || angle.z() != 0;
            if (rotated)
                rotation = osg::Quat(
                    angle.x(), osg::Vec3(1, 0, 0), angle.y(), osg::Vec3(0, 1, 0), angle.z(), osg::Vec3(0, 0, 1));
            const auto rotatedAxis = [&](const osg::Vec3d& value) { return viewAxis(rotation * value) * size; };
            auto right = rotated ? rotatedAxis(baseX) : unrotatedRight * size;
            auto up = rotated ? rotatedAxis(baseY) : unrotatedUp * size;
            if (particle.getShape() == osgParticle::Particle::LINE)
            {
                const auto velocity = particle.getVelocity();
                const auto length = velocity.length();
                if (length < 1e-12)
                    continue;
                up = axis(velocity) * (size * .5 / length);
                center += up;
                right = up ^ osg::Vec3d(0, 0, 1);
                right.normalize();
                right *= size * .025;
            }
            float near = 1;
            if (plume && plume->mGrow && particle.getLifeTime() > 0)
            {
                const double part = std::clamp(particle.getAge() / particle.getLifeTime(), 0.0, 1.0);
                // Narrow at first: it must not come out through the sides of
                // its chimney.
                const double wider = 1 + (-0.55 + (half ? 4.4 : 3.1) * std::sqrt(part) * part) * growth;
                right *= wider;
                up *= wider;
                // Gone before the viewer stands in it: a puff that fills the
                // view shows nothing and costs the most.
                near = static_cast<float>(std::clamp((center.length() / up.length() - 0.6) / 1.4, 0.0, 1.0)
                    * (0.4 + 0.6 * growth));
                if (near <= 0.01f)
                    continue;
            }
            const std::array corners{ center - right - up, center + right - up, center + right + up,
                center - right + up };
            const float s = particle.getSTexCoord(), t = particle.getTTexCoord();
            const float ds = particle.getSTexTile(), dt = particle.getTTexTile();
            const std::array<std::array<float, 2>, 4> uv{ { { s, t }, { s + ds, t }, { s + ds, t + dt },
                { s, t + dt } } };
            std::array<std::uint8_t, 4> packedColor;
            for (unsigned channel = 0; channel < 4; ++channel)
                packedColor[channel] = static_cast<std::uint8_t>(std::clamp(color[channel], 0.f, 1.f) * 255.f + .5f);
            const float alpha = std::clamp(color.a() * particle.getCurrentAlpha() * near * near, 0.f, 1.f);
            // For shaders that draw their own flames and smoke: a number that
            // stays the particle's, its age as part of its life, its size.
            const float number = static_cast<float>((static_cast<std::uint32_t>(index) * 2654435761u) >> 16) / 65536.f;
            const auto life = particle.getLifeTime();
            const float age = life > 0 ? static_cast<float>(std::clamp(particle.getAge() / life, 0.0, 1.0)) : 0.f;
            for (unsigned j = 0; j < corners.size(); ++j)
            {
                auto& vertex = vertices[count * 4 + j];
                std::copy_n(corners[j].ptr(), 3, vertex.mPosition.begin());
                vertex.mUV = uv[j];
                vertex.mColor = packedColor;
                vertex.mAlpha = alpha;
                vertex.mMaskUV = { number, age };
                vertex.mUV2 = { static_cast<float>(up.length()), static_cast<float>(freshSize) };
                if (plume)
                {
                    const osg::Vec3f place((osg::Vec3d(corners[j]) * modelFromView - plume->mRisen) / freshSize);
                    vertex.mNormal = { place.x(), place.y(), place.z() };
                }
                else
                    vertex.mNormal = { 0, 0, 1 };
            }
            ++count;
        }
        return count * 6;
    }
}
