#include "TestPatterns.h"

#include <QDateTime>
#include <QDebug>

#include <algorithm>
#include <array>
#include <cmath>
#include <random>

namespace example_camera
{
    namespace
    {
        constexpr double kPi = 3.14159265358979323846;
        constexpr double kTwoPi = 2.0 * kPi;

        struct Bead
        {
            double x;
            double y;
            double brightness;
        };

        constexpr std::array<Bead, 32> kBeads{{
            {0.08, 0.10, 0.91}, {0.19, 0.08, 0.84}, {0.32, 0.12, 0.98},
            {0.46, 0.07, 0.88}, {0.62, 0.11, 0.94}, {0.77, 0.08, 0.82},
            {0.91, 0.13, 0.96}, {0.13, 0.25, 0.87}, {0.29, 0.29, 1.00},
            {0.48, 0.23, 0.83}, {0.69, 0.27, 0.92}, {0.87, 0.31, 0.86},
            {0.08, 0.43, 0.95}, {0.24, 0.47, 0.81}, {0.42, 0.39, 0.90},
            {0.61, 0.45, 0.97}, {0.80, 0.42, 0.85}, {0.94, 0.50, 0.93},
            {0.14, 0.63, 0.89}, {0.34, 0.58, 0.99}, {0.53, 0.66, 0.84},
            {0.72, 0.61, 0.96}, {0.89, 0.68, 0.80}, {0.07, 0.82, 0.92},
            {0.22, 0.88, 0.86}, {0.39, 0.79, 0.95}, {0.58, 0.86, 0.82},
            {0.76, 0.81, 0.98}, {0.92, 0.89, 0.88}, {0.47, 0.94, 0.91},
            {0.30, 0.70, 0.85}, {0.67, 0.75, 0.94}
        }};

        // Pairs closer than the resolution, to judge how well an analysis separates them
        constexpr std::array<Bead, 8> kBeadDoublets{{
            {0.175, 0.176, 1.00}, {0.191, 0.176, 0.92},
            {0.535, 0.335, 0.88}, {0.551, 0.335, 0.96},
            {0.365, 0.515, 0.98}, {0.381, 0.515, 0.86},
            {0.705, 0.925, 0.91}, {0.721, 0.925, 1.00}
        }};

        // A separable Gaussian blur that repeats the edge pixels beyond the border
        void blur(std::vector<float>& image, int width, int height, double sigma)
        {
            const int radius = static_cast<int>(std::ceil(3.0 * sigma));
            std::vector<float> kernel(static_cast<std::size_t>(2 * radius + 1));
            float sum = 0.0f;
            for (int offset = -radius; offset <= radius; ++offset)
            {
                const float weight = static_cast<float>(std::exp(-offset * offset / (2.0 * sigma * sigma)));
                kernel[static_cast<std::size_t>(offset + radius)] = weight;
                sum += weight;
            }
            for (float& weight : kernel)
            {
                weight /= sum;
            }

            std::vector<float> pass(image.size());
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    float value = 0.0f;
                    for (int offset = -radius; offset <= radius; ++offset)
                    {
                        const int source = std::clamp(x + offset, 0, width - 1);
                        value += kernel[static_cast<std::size_t>(offset + radius)]
                               * image[static_cast<std::size_t>(y) * width + source];
                    }
                    pass[static_cast<std::size_t>(y) * width + x] = value;
                }
            }
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    float value = 0.0f;
                    for (int offset = -radius; offset <= radius; ++offset)
                    {
                        const int source = std::clamp(y + offset, 0, height - 1);
                        value += kernel[static_cast<std::size_t>(offset + radius)]
                               * pass[static_cast<std::size_t>(source) * width + x];
                    }
                    image[static_cast<std::size_t>(y) * width + x] = value;
                }
            }
        }
    }

    QStringList testPatternNames()
    {
        return {QStringLiteral("Moving Spot"),
                QStringLiteral("Gradient"),
                QStringLiteral("Hologram"),
                QStringLiteral("Red Blood Cells"),
                QStringLiteral("Fluorescent Beads"),
                QStringLiteral("iSCAT Landing"),
                QStringLiteral("Brownian Particles"),
                QStringLiteral("3D Beads"),
                QStringLiteral("USAF Target"),
                QStringLiteral("Dividing Cells")};
    }

    QString testPatternName(TestPattern pattern)
    {
        return testPatternNames().at(static_cast<int>(pattern));
    }

    bool testPatternFromName(const QString& name, TestPattern& pattern)
    {
        const qsizetype index = testPatternNames().indexOf(name);
        if (index < 0)
        {
            return false;
        }
        pattern = static_cast<TestPattern>(index);
        return true;
    }

    TestPatterns::TestPatterns(int sensorWidth, int sensorHeight)
        : m_sensorWidth(sensorWidth)
          , m_sensorHeight(sensorHeight)
    {
        layOutBloodCells();
        layOutBeads();
        layOutLanding();
        layOutBrownian();
        layOutBeads3D();
        layOutUsafTarget();
        layOutNuclei();
    }

    void TestPatterns::render(TestPattern pattern,
                              quint64 frameIndex,
                              double focusUm,
                              double stageXUm,
                              double stageYUm,
                              int roiX,
                              int roiY,
                              int roiWidth,
                              int roiHeight,
                              std::vector<double>& intensities) const
    {
        intensities.resize(static_cast<std::size_t>(roiWidth) * roiHeight);
        if (pattern == TestPattern::IscatLanding)
        {
            renderLanding(frameIndex, roiX, roiY, roiWidth, roiHeight, intensities);
            return;
        }
        if (pattern == TestPattern::BrownianParticles)
        {
            renderBrownian(frameIndex, roiX, roiY, roiWidth, roiHeight, intensities);
            return;
        }
        if (pattern == TestPattern::Beads3D)
        {
            renderBeads3D(focusUm, stageXUm, stageYUm, roiX, roiY, roiWidth, roiHeight, intensities);
            return;
        }
        if (pattern == TestPattern::DividingCells)
        {
            renderNuclei(focusUm, stageXUm, stageYUm, roiX, roiY, roiWidth, roiHeight, intensities);
            return;
        }
        if (pattern == TestPattern::UsafTarget)
        {
            renderUsafTarget(focusUm, stageXUm, stageYUm, roiX, roiY, roiWidth, roiHeight, intensities);
            return;
        }
        const double angle = kTwoPi * static_cast<double>(frameIndex % 200) / 200.0;
        const double spotX = m_sensorWidth * (0.5 + 0.3 * std::cos(angle));
        const double spotY = m_sensorHeight * (0.5 + 0.3 * std::sin(angle));
        const double spotSigma = 0.04 * std::min(m_sensorWidth, m_sensorHeight);
        for (int y = 0; y < roiHeight; ++y)
        {
            const int sensorY = roiY + y;
            for (int x = 0; x < roiWidth; ++x)
            {
                const int sensorX = roiX + x;
                const std::size_t sensorIndex = static_cast<std::size_t>(sensorY) * m_sensorWidth + sensorX;
                // The +1 order of the hologram carriers lies in the upper half of the spectrum, at (48, -32), where
                // the DHM reconstruction looks for it, so that the phase comes out with the right sign
                const double carrier = kTwoPi * (48.0 * sensorX / m_sensorWidth - 32.0 * sensorY / m_sensorHeight);
                double intensity = 0.0;
                switch (pattern)
                {
                case TestPattern::MovingSpot:
                {
                    // A bright spot circles over a dim gradient
                    const double dx = sensorX - spotX;
                    const double dy = sensorY - spotY;
                    intensity = 10.0 + 20.0 * sensorX / m_sensorWidth
                              + 200.0 * std::exp(-(dx * dx + dy * dy) / (2.0 * spotSigma * spotSigma));
                    break;
                }
                case TestPattern::Gradient:
                    intensity = static_cast<double>((sensorX + sensorY + frameIndex) & 0xffu);
                    break;
                case TestPattern::Hologram:
                {
                    // An off axis hologram of two smooth objects whose phase drifts slowly
                    const double nx = (sensorX - 0.5 * m_sensorWidth) / m_sensorWidth;
                    const double ny = (sensorY - 0.5 * m_sensorHeight) / m_sensorHeight;
                    const double amplitude = 0.65 * std::exp(-35.0 * (nx * nx + ny * ny))
                                           + 0.35 * std::exp(-90.0 * ((nx - 0.18) * (nx - 0.18)
                                                                      + (ny + 0.12) * (ny + 0.12)));
                    const double phase = 18.0 * (nx * nx + ny * ny) + 0.015 * static_cast<double>(frameIndex);
                    intensity = 70.0 + 55.0 * amplitude * amplitude + 120.0 * amplitude * std::cos(carrier + phase);
                    break;
                }
                case TestPattern::RedBloodCells:
                {
                    // An off axis hologram of a thin layer of red blood cells. The reference wave is much stronger
                    // than the light of the cells, as in a real setup, so the fringes have a contrast of about one
                    // half, and the cells take some of the light, which dims the fringes over them.
                    constexpr double kReferenceAmplitude = 11.8;
                    constexpr double kObjectScale = 4.1;
                    const double object = kObjectScale * 0.8 * m_cellAmplitude[sensorIndex];
                    intensity = kReferenceAmplitude * kReferenceAmplitude + object * object
                              + 2.0 * kReferenceAmplitude * object * std::cos(carrier + m_cellPhase[sensorIndex]);
                    break;
                }
                case TestPattern::FluorescentBeads:
                    intensity = m_beads[sensorIndex];
                    break;
                case TestPattern::IscatLanding:
                case TestPattern::BrownianParticles:
                case TestPattern::Beads3D:
                case TestPattern::UsafTarget:
                case TestPattern::DividingCells:
                    break;
                }
                intensities[static_cast<std::size_t>(y) * roiWidth + x] = intensity;
            }
        }
    }

    // Lays out red blood cells that do not touch, each a biconcave disc, and works out the amplitude and the phase
    // that a plane wave takes on passing through them. The thickness follows the shape of Evans and Fung, scaled to a
    // rim of 2.4 micrometers, and the phase is 2 pi times the difference of the refractive index of the cell and the
    // medium (0.06) times the thickness, over the wavelength (0.633 micrometers).
    void TestPatterns::layOutBloodCells()
    {
        const std::size_t count = static_cast<std::size_t>(m_sensorWidth) * m_sensorHeight;
        m_cellAmplitude.assign(count, 1.0f);
        m_cellPhase.assign(count, 0.0f);

        constexpr double kC0 = 0.207161;
        constexpr double kC2 = 2.002558;
        constexpr double kC4 = -1.122762;
        const auto shape = [](double rho)
        {
            return std::sqrt(std::max(0.0, 1.0 - rho * rho)) * (kC0 + kC2 * rho * rho + kC4 * rho * rho * rho * rho);
        };
        double peak = 0.0;
        for (int step = 0; step <= 1000; ++step)
        {
            peak = std::max(peak, shape(step / 1000.0));
        }
        constexpr double kPeakThicknessUm = 2.4;
        constexpr double kPhasePerMicrometer = kTwoPi * 0.06 / 0.633;

        // The field is about 60 micrometers wide and a cell about 7.8 micrometers across
        const double radiusBase = 0.065 * std::min(m_sensorWidth, m_sensorHeight);
        struct Cell
        {
            double x;
            double y;
            double radius;
            double squeeze;
            double angle;
        };
        std::vector<Cell> cells;
        std::mt19937 layout(20240601u);
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        for (int attempt = 0; attempt < 4000 && cells.size() < 24; ++attempt)
        {
            Cell cell;
            cell.radius = radiusBase * (0.9 + 0.2 * unit(layout));
            cell.squeeze = 0.85 + 0.15 * unit(layout);
            cell.angle = kPi * unit(layout);
            cell.x = cell.radius + unit(layout) * (m_sensorWidth - 2.0 * cell.radius);
            cell.y = cell.radius + unit(layout) * (m_sensorHeight - 2.0 * cell.radius);
            const bool free = std::none_of(cells.begin(), cells.end(), [&](const Cell& other)
            {
                return std::hypot(cell.x - other.x, cell.y - other.y) <= 1.08 * (cell.radius + other.radius);
            });
            if (free)
            {
                cells.push_back(cell);
            }
        }

        for (const Cell& cell : cells)
        {
            const int reach = static_cast<int>(std::ceil(cell.radius * 1.05));
            const int minX = std::max(0, static_cast<int>(cell.x) - reach);
            const int maxX = std::min(m_sensorWidth - 1, static_cast<int>(cell.x) + reach);
            const int minY = std::max(0, static_cast<int>(cell.y) - reach);
            const int maxY = std::min(m_sensorHeight - 1, static_cast<int>(cell.y) + reach);
            const double cosine = std::cos(cell.angle);
            const double sine = std::sin(cell.angle);
            for (int y = minY; y <= maxY; ++y)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    const double dx = x + 0.5 - cell.x;
                    const double dy = y + 0.5 - cell.y;
                    // The cell is a little flattened along one direction
                    const double u = (dx * cosine + dy * sine) / cell.radius;
                    const double v = (-dx * sine + dy * cosine) / (cell.radius * cell.squeeze);
                    const double rho = std::sqrt(u * u + v * v);
                    if (rho >= 1.0)
                    {
                        continue;
                    }
                    const double thicknessUm = kPeakThicknessUm * shape(rho) / peak;
                    const std::size_t index = static_cast<std::size_t>(y) * m_sensorWidth + x;
                    m_cellPhase[index] = static_cast<float>(kPhasePerMicrometer * thicknessUm);
                    // Hemoglobin takes light, more where the cell is thick
                    m_cellAmplitude[index] = static_cast<float>(1.0 - 0.5 * thicknessUm / kPeakThicknessUm);
                }
            }
        }

        // A microscope does not see the sharp edge of a cell: its resolution and the size of a pixel soften it.
        // Without this the thickness drops to zero at the rim with an infinite slope, which spreads over the whole
        // spectrum and comes back from the reconstruction as ripples around the cells.
        const double blurSigma = std::max(1.0, 0.004 * std::min(m_sensorWidth, m_sensorHeight));
        blur(m_cellPhase, m_sensorWidth, m_sensorHeight, blurSigma);
        blur(m_cellAmplitude, m_sensorWidth, m_sensorHeight, blurSigma);
    }

    // A still field of beads, each a Gaussian point spread function of about 4 pixels FWHM at 256 pixels
    void TestPatterns::layOutBeads()
    {
        m_beads.assign(static_cast<std::size_t>(m_sensorWidth) * m_sensorHeight, 3.0f);
        const double resolutionScale = std::min(m_sensorWidth, m_sensorHeight) / 256.0;
        const double sigma = 4.0 * resolutionScale / 2.354820045;
        const int radius = static_cast<int>(std::ceil(4.0 * sigma));
        const auto drawBead = [&](const Bead& bead)
        {
            const double centerX = bead.x * m_sensorWidth;
            const double centerY = bead.y * m_sensorHeight;
            const int minX = std::max(0, static_cast<int>(std::floor(centerX)) - radius);
            const int maxX = std::min(m_sensorWidth - 1, static_cast<int>(std::floor(centerX)) + radius);
            const int minY = std::max(0, static_cast<int>(std::floor(centerY)) - radius);
            const int maxY = std::min(m_sensorHeight - 1, static_cast<int>(std::floor(centerY)) + radius);
            for (int y = minY; y <= maxY; ++y)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    const double dx = x + 0.5 - centerX;
                    const double dy = y + 0.5 - centerY;
                    m_beads[static_cast<std::size_t>(y) * m_sensorWidth + x]
                        += static_cast<float>(245.0 * bead.brightness * std::exp(-(dx * dx + dy * dy)
                                                                                 / (2.0 * sigma * sigma)));
                }
            }
        };
        for (const Bead& bead : kBeads)
        {
            drawBead(bead);
        }
        for (const Bead& bead : kBeadDoublets)
        {
            drawBead(bead);
        }
    }

    namespace
    {
        // The level of the reference light, 2880 counts of the 12-bit sensor at the default exposure, where the
        // shot noise of one frame is about 1.9 % of the signal
        constexpr double kLandingBackground = 180.0;
        // The landings repeat after this many frames. Time runs on a circle, so a particle that lands near the
        // end of one round stays into the next, and the surface never empties at once.
        constexpr quint64 kLandingPeriod = 100000;
        // One landing every 200 frames on average
        constexpr double kFramesPerLanding = 200.0;
        // How long a particle stays on average before it leaves, which keeps about 30 on the surface
        constexpr double kFramesOnSurface = 6000.0;
    }

    // Lays out the scattering of the glass and the particles that land on it over one period. The glass varies
    // the light by a few percent, much more than one particle does, as on a real cover slip; flat field or
    // reference correction takes it out. The particles land at random times and places, each with a contrast of
    // 2 to 4 %, about the shot noise of a pixel in one frame, so they are seen clearly only after averaging as DRA
    // does. Each stays
    // for a random time and then leaves, as particles that bind and unbind.
    void TestPatterns::layOutLanding()
    {
        const std::size_t count = static_cast<std::size_t>(m_sensorWidth) * m_sensorHeight;
        std::mt19937 layout(20261123u);
        std::normal_distribution<float> normal(0.0f, 1.0f);
        m_glass.resize(count);
        for (float& value : m_glass)
        {
            value = normal(layout);
        }
        const double resolutionScale = std::min(m_sensorWidth, m_sensorHeight) / 256.0;
        blur(m_glass, m_sensorWidth, m_sensorHeight, 1.5 * resolutionScale);
        double sumSquares = 0.0;
        for (const float value : m_glass)
        {
            sumSquares += static_cast<double>(value) * value;
        }
        const float scale = static_cast<float>(0.03 / std::sqrt(sumSquares / static_cast<double>(count)));
        for (float& value : m_glass)
        {
            value *= scale;
        }

        std::exponential_distribution<double> wait(1.0 / kFramesPerLanding);
        std::exponential_distribution<double> stay(1.0 / kFramesOnSurface);
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        double frame = wait(layout);
        while (frame < static_cast<double>(kLandingPeriod))
        {
            m_landings.push_back({static_cast<quint64>(frame),
                                  static_cast<quint64>(std::min(stay(layout), 0.5 * kLandingPeriod)),
                                  m_sensorWidth * (0.05 + 0.9 * unit(layout)),
                                  m_sensorHeight * (0.05 + 0.9 * unit(layout)),
                                  0.02 + 0.02 * unit(layout)});
            frame += wait(layout);
        }
    }

    // The reference light over the glass, darkened by the particles that have landed. A particle in focus is a
    // dark spot of the width of the resolution with a faint bright ring, from the interference of the light it
    // scatters with the reference.
    void TestPatterns::renderLanding(quint64 frameIndex, int roiX, int roiY, int roiWidth, int roiHeight,
                                     std::vector<double>& intensities) const
    {
        for (int y = 0; y < roiHeight; ++y)
        {
            for (int x = 0; x < roiWidth; ++x)
            {
                const std::size_t sensorIndex = static_cast<std::size_t>(roiY + y) * m_sensorWidth + roiX + x;
                intensities[static_cast<std::size_t>(y) * roiWidth + x] = 1.0 + m_glass[sensorIndex];
            }
        }

        const double resolutionScale = std::min(m_sensorWidth, m_sensorHeight) / 256.0;
        const double sigma = 4.0 * resolutionScale / 2.354820045;
        const int radius = static_cast<int>(std::ceil(4.0 * sigma));
        const quint64 now = frameIndex % kLandingPeriod;
        for (const Landing& landing : m_landings)
        {
            if ((now + kLandingPeriod - landing.frame) % kLandingPeriod >= landing.dwell)
            {
                continue;
            }
            const int minX = std::max(roiX, static_cast<int>(landing.x) - radius);
            const int maxX = std::min(roiX + roiWidth - 1, static_cast<int>(landing.x) + radius);
            const int minY = std::max(roiY, static_cast<int>(landing.y) - radius);
            const int maxY = std::min(roiY + roiHeight - 1, static_cast<int>(landing.y) + radius);
            for (int y = minY; y <= maxY; ++y)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    const double dx = x + 0.5 - landing.x;
                    const double dy = y + 0.5 - landing.y;
                    const double r = std::sqrt(dx * dx + dy * dy);
                    const double spot = std::exp(-r * r / (2.0 * sigma * sigma)) * std::cos(kPi * r / (2.0 * sigma));
                    intensities[static_cast<std::size_t>(y - roiY) * roiWidth + x - roiX] *= 1.0 - landing.contrast * spot;
                }
            }
        }

        for (double& intensity : intensities)
        {
            intensity *= kLandingBackground;
        }
    }

    namespace
    {
        constexpr int kBrownianParticles = 40;
        // The walks repeat after this many frames
        constexpr int kBrownianPeriod = 10000;
        // Each coordinate moves by a normal step of this standard deviation per frame, in pixels at 256 pixels,
        // so the mean squared displacement grows by 2 * 1.2^2 pixels^2 per frame in each axis
        constexpr double kBrownianStep = 1.2;

        // A coordinate walked past an edge comes back as from a mirror, so a track never jumps across the field
        double reflect(double value, double size)
        {
            const double period = 2.0 * size;
            double folded = std::fmod(value, period);
            if (folded < 0.0)
            {
                folded += period;
            }
            return folded < size ? folded : period - folded;
        }
    }

    // Lays out fluorescent particles that diffuse freely, each a random walk, for trying out tracking and the
    // mean squared displacement on a known diffusion
    void TestPatterns::layOutBrownian()
    {
        std::mt19937 layout(20261129u);
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        const double resolutionScale = std::min(m_sensorWidth, m_sensorHeight) / 256.0;
        std::normal_distribution<double> step(0.0, kBrownianStep * resolutionScale);
        m_walks.resize(static_cast<std::size_t>(kBrownianParticles) * kBrownianPeriod * 2);
        m_walkBrightness.resize(kBrownianParticles);
        for (int particle = 0; particle < kBrownianParticles; ++particle)
        {
            m_walkBrightness[static_cast<std::size_t>(particle)] = static_cast<float>(0.6 + 0.4 * unit(layout));
            double x = m_sensorWidth * unit(layout);
            double y = m_sensorHeight * unit(layout);
            for (int frame = 0; frame < kBrownianPeriod; ++frame)
            {
                const std::size_t index = (static_cast<std::size_t>(particle) * kBrownianPeriod + frame) * 2;
                m_walks[index] = static_cast<float>(reflect(x, m_sensorWidth));
                m_walks[index + 1] = static_cast<float>(reflect(y, m_sensorHeight));
                x += step(layout);
                y += step(layout);
            }
        }
    }

    // The particles at a frame, each a Gaussian point spread function of about 4 pixels FWHM at 256 pixels on a
    // dim background
    void TestPatterns::renderBrownian(quint64 frameIndex, int roiX, int roiY, int roiWidth, int roiHeight,
                                      std::vector<double>& intensities) const
    {
        std::fill(intensities.begin(), intensities.end(), 8.0);
        const double resolutionScale = std::min(m_sensorWidth, m_sensorHeight) / 256.0;
        const double sigma = 4.0 * resolutionScale / 2.354820045;
        const int radius = static_cast<int>(std::ceil(4.0 * sigma));
        const int frame = static_cast<int>(frameIndex % kBrownianPeriod);
        for (int particle = 0; particle < kBrownianParticles; ++particle)
        {
            const std::size_t index = (static_cast<std::size_t>(particle) * kBrownianPeriod + frame) * 2;
            const double centerX = m_walks[index];
            const double centerY = m_walks[index + 1];
            const double peak = 200.0 * m_walkBrightness[static_cast<std::size_t>(particle)];
            const int minX = std::max(roiX, static_cast<int>(centerX) - radius);
            const int maxX = std::min(roiX + roiWidth - 1, static_cast<int>(centerX) + radius);
            const int minY = std::max(roiY, static_cast<int>(centerY) - radius);
            const int maxY = std::min(roiY + roiHeight - 1, static_cast<int>(centerY) + radius);
            for (int y = minY; y <= maxY; ++y)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    const double dx = x + 0.5 - centerX;
                    const double dy = y + 0.5 - centerY;
                    intensities[static_cast<std::size_t>(y - roiY) * roiWidth + x - roiX]
                        += peak * std::exp(-(dx * dx + dy * dy) / (2.0 * sigma * sigma));
                }
            }
        }
    }

    namespace
    {
        // The beads in one field of view of the sensor
        constexpr int kBeads3D = 500;
        // The beads fill this many fields of view in each direction, centred on the view at the zero of
        // the stage, so a moved stage still looks at beads
        constexpr int kBeads3DFields = 3;
        // The beads fill a layer this deep around the zero of the focus, in micrometers
        constexpr double kBeads3DDepthUm = 40.0;
        // The distance from focus at which the spot of a bead has widened by the square root of 2, the
        // Rayleigh range of a Gaussian beam, in micrometers
        constexpr double kRayleighRangeUm = 1.5;
        // The wavelength of the light, in micrometers
        constexpr double kWavelengthUm = 0.5;

        // The FWHM of a spot in focus in pixels. The camera samples the spot as a camera matched to its
        // objective does, at about the Nyquist rate, at every size of the sensor. A spot that grew with the
        // sensor was 8 pixels wide at 512 pixels, so even the image in focus looked soft.
        constexpr double kFocusFwhmPixels = 2.5;
        constexpr double kFocusSigma = kFocusFwhmPixels / 2.354820045;

        // The pixel size that matches kRayleighRangeUm: a Gaussian beam with z_R = pi w0^2 / lambda has the
        // waist w0 = sqrt(z_R lambda / pi) = 0.489 um at lambda = 0.5 um, and the FWHM of its intensity is
        // w0 sqrt(2 ln 2) = 0.575 um. That is kFocusFwhmPixels, so a pixel is 0.230 um.
        double pixelSizeUm()
        {
            const double waistUm = std::sqrt(kRayleighRangeUm * kWavelengthUm / kPi);
            return waistUm * std::sqrt(2.0 * std::log(2.0)) / kFocusFwhmPixels;
        }
    }

    // Lays out fluorescent beads at random places in a layer of kBeads3DDepthUm, for Z series that
    // show the depth of a sample
    void TestPatterns::layOutBeads3D()
    {
        std::mt19937 layout(20261130u);
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        const int beads = kBeads3D * kBeads3DFields * kBeads3DFields;
        const double offset = (kBeads3DFields - 1) / 2.0;
        m_beads3D.reserve(beads);
        for (int bead = 0; bead < beads; ++bead)
        {
            m_beads3D.push_back({m_sensorWidth * (kBeads3DFields * unit(layout) - offset),
                                 m_sensorHeight * (kBeads3DFields * unit(layout) - offset),
                                 kBeads3DDepthUm * (unit(layout) - 0.5),
                                 0.5 + 0.5 * unit(layout)});
        }
    }

    // The beads seen at a focus and a stage position. A bead in focus is a spot of kFocusFwhmPixels FWHM; out
    // of focus its spot widens as a Gaussian beam does, and its light spreads over the wider spot, so
    // the light of a bead stays the same at every focus. Moving the stage by +x um moves the sample, so the image
    // moves by -x / pixelSizeUm pixels on the sensor.
    void TestPatterns::renderBeads3D(double focusUm, double stageXUm, double stageYUm, int roiX, int roiY,
                                     int roiWidth, int roiHeight, std::vector<double>& intensities) const
    {
        std::fill(intensities.begin(), intensities.end(), 4.0);
        const double sigmaInFocus = kFocusSigma;
        const double pixelUm = pixelSizeUm();
        const double shiftX = -stageXUm / pixelUm;
        const double shiftY = -stageYUm / pixelUm;
        for (const Bead3D& bead : m_beads3D)
        {
            const double defocus = (bead.z - focusUm) / kRayleighRangeUm;
            const double sigma = sigmaInFocus * std::sqrt(1.0 + defocus * defocus);
            const double peak = 240.0 * bead.brightness * (sigmaInFocus * sigmaInFocus) / (sigma * sigma);
            // A spot that no longer rises above a tenth of a count is left out
            if (peak < 0.1)
            {
                continue;
            }
            const double beadX = bead.x + shiftX;
            const double beadY = bead.y + shiftY;
            const int radius = static_cast<int>(std::ceil(3.0 * sigma));
            // The beads beside the view are skipped here. floor, not a cast, since a moved stage puts beads at
            // negative pixels, which a cast rounds towards zero.
            const int minX = std::max(roiX, static_cast<int>(std::floor(beadX)) - radius);
            const int maxX = std::min(roiX + roiWidth - 1, static_cast<int>(std::floor(beadX)) + radius);
            const int minY = std::max(roiY, static_cast<int>(std::floor(beadY)) - radius);
            const int maxY = std::min(roiY + roiHeight - 1, static_cast<int>(std::floor(beadY)) + radius);
            for (int y = minY; y <= maxY; ++y)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    const double dx = x + 0.5 - beadX;
                    const double dy = y + 0.5 - beadY;
                    intensities[static_cast<std::size_t>(y - roiY) * roiWidth + x - roiX]
                        += peak * std::exp(-(dx * dx + dy * dy) / (2.0 * sigma * sigma));
                }
            }
        }
    }

    // Lays out groups 7 to 10 of a USAF 1951 resolution target. Element E of group G has 2^(G + (E - 1) / 6)
    // line pairs per millimeter, and each element is three bars of 5 line widths by one, spaced by one line
    // width, once horizontal and once vertical beside it. The elements of a group stand in a column, 2 line
    // widths apart, and the columns stand side by side with their tops level. Groups 8 to 10 and part of group
    // 7 fill the view at the zero of the stage, and the limit of resolution, a spot of 0.575 um FWHM, falls in
    // group 10.
    void TestPatterns::layOutUsafTarget()
    {
        constexpr double kTopUm = -50.0;
        const double groupLeftUm[] = {-54.0, -2.0, 25.0, 41.0};
        for (int group = 7; group <= 10; ++group)
        {
            double top = kTopUm;
            const double left = groupLeftUm[group - 7];
            for (int element = 1; element <= 6; ++element)
            {
                const double width = 1000.0 / (2.0 * std::pow(2.0, group + (element - 1) / 6.0));
                for (int bar = 0; bar < 3; ++bar)
                {
                    const double offset = 2.0 * bar * width;
                    m_usafBars.push_back({left, top + offset, left + 5.0 * width, top + offset + width});
                    m_usafBars.push_back({left + 7.0 * width + offset, top,
                                          left + 8.0 * width + offset, top + 5.0 * width});
                }
                top += 7.0 * width;
            }
        }
    }

    // The target in transmitted light at a focus and a stage position: opaque chrome bars on clear glass in the
    // plane of the zero of the focus. Its image is the bars blurred by the spot of the beads at the same defocus,
    // a Gaussian, so each bar takes from each pixel the light the Gaussian puts behind the bar, which is a product
    // of error functions in x and y. The bars do not overlap, so what they take adds up.
    void TestPatterns::renderUsafTarget(double focusUm, double stageXUm, double stageYUm, int roiX, int roiY,
                                        int roiWidth, int roiHeight, std::vector<double>& intensities) const
    {
        constexpr double kBackground = 180.0;
        std::fill(intensities.begin(), intensities.end(), 0.0);
        const double defocus = focusUm / kRayleighRangeUm;
        const double sigma = kFocusSigma * std::sqrt(1.0 + defocus * defocus);
        const double pixelUm = pixelSizeUm();
        const double centreX = m_sensorWidth / 2.0 - stageXUm / pixelUm;
        const double centreY = m_sensorHeight / 2.0 - stageYUm / pixelUm;
        const double scale = 1.0 / (std::sqrt(2.0) * sigma);
        const int reach = static_cast<int>(std::ceil(4.0 * sigma));
        std::vector<double> columns;
        std::vector<double> rows;
        for (const Bar& bar : m_usafBars)
        {
            const double left = centreX + bar.left / pixelUm;
            const double right = centreX + bar.right / pixelUm;
            const double top = centreY + bar.top / pixelUm;
            const double bottom = centreY + bar.bottom / pixelUm;
            const int minX = std::max(roiX, static_cast<int>(std::floor(left)) - reach);
            const int maxX = std::min(roiX + roiWidth - 1, static_cast<int>(std::floor(right)) + reach);
            const int minY = std::max(roiY, static_cast<int>(std::floor(top)) - reach);
            const int maxY = std::min(roiY + roiHeight - 1, static_cast<int>(std::floor(bottom)) + reach);
            if (minX > maxX || minY > maxY)
            {
                continue;
            }
            columns.resize(static_cast<std::size_t>(maxX - minX + 1));
            for (int x = minX; x <= maxX; ++x)
            {
                columns[x - minX] = 0.5 * (std::erf((x + 0.5 - left) * scale) - std::erf((x + 0.5 - right) * scale));
            }
            rows.resize(static_cast<std::size_t>(maxY - minY + 1));
            for (int y = minY; y <= maxY; ++y)
            {
                rows[y - minY] = 0.5 * (std::erf((y + 0.5 - top) * scale) - std::erf((y + 0.5 - bottom) * scale));
            }
            for (int y = minY; y <= maxY; ++y)
            {
                double* line = intensities.data() + static_cast<std::size_t>(y - roiY) * roiWidth;
                for (int x = minX; x <= maxX; ++x)
                {
                    line[x - roiX] += rows[y - minY] * columns[x - minX];
                }
            }
        }
        for (double& intensity : intensities)
        {
            intensity = kBackground * (1.0 - intensity);
        }
    }
}

namespace example_camera
{
    namespace
    {
        // A nucleus of a cultured mammalian cell, 10 um across, in a monolayer about 25 um from one
        // nucleus to the next
        constexpr double kNucleusRadiusUm = 5.0;
        constexpr double kNucleusSpacingUm = 25.0;
        // Mitosis as a nucleus stained for DNA shows it: in prometaphase and metaphase the chromatin
        // condenses into a plate 10 um long and 3 um wide, in anaphase the two sets of chromosomes move
        // apart at about 1.5 um/min each, and in telophase they decondense into two daughter nuclei of half
        // the area. The DNA, and so the light, stays the same throughout.
        constexpr double kPrometaphaseMin = 10.0;
        constexpr double kAnaphaseMin = 4.0;
        constexpr double kTelophaseMin = 6.0;
        constexpr double kPlateHalfLengthUm = 5.0;
        constexpr double kPlateHalfWidthUm = 1.5;
        constexpr double kAnaphaseSeparationUm = 12.0;
        constexpr double kDaughterSeparationUm = 14.0;
    }

    // Lays out nuclei on a jittered grid over 3 x 3 fields of view and picks none, one or two of them,
    // each with a moment 2 to 10 minutes after the start at which it divides, all anew at every start, so
    // that a watcher of the fields is tried on a scene it has not seen. What was picked goes to the log.
    void TestPatterns::layOutNuclei()
    {
        std::random_device device;
        std::mt19937 chance(device());
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        const double pixelUm = pixelSizeUm();
        const double halfWidthUm = 1.5 * m_sensorWidth * pixelUm;
        const double halfHeightUm = 1.5 * m_sensorHeight * pixelUm;
        for (double y = -halfHeightUm; y < halfHeightUm; y += kNucleusSpacingUm)
        {
            for (double x = -halfWidthUm; x < halfWidthUm; x += kNucleusSpacingUm)
            {
                m_nuclei.push_back({x + kNucleusSpacingUm * (0.5 + 0.4 * (unit(chance) - 0.5)),
                                    y + kNucleusSpacingUm * (0.5 + 0.4 * (unit(chance) - 0.5)),
                                    2.0 * (unit(chance) - 0.5),
                                    0.7 + 0.3 * unit(chance)});
            }
        }

        // The image centre is the position the stage moves to, so the view at the zero of the stage shows
        // the sample from -width/2 to width/2, and the fields beside it are one view further. A nucleus
        // that divides lies far enough inside its field for both daughters to stay in it.
        const double fieldWidthUm = m_sensorWidth * pixelUm;
        const double fieldHeightUm = m_sensorHeight * pixelUm;
        std::vector<std::size_t> inside;
        for (std::size_t index = 0; index < m_nuclei.size(); ++index)
        {
            const double x = m_nuclei[index].x - fieldWidthUm * std::round(m_nuclei[index].x / fieldWidthUm);
            const double y = m_nuclei[index].y - fieldHeightUm * std::round(m_nuclei[index].y / fieldHeightUm);
            if (std::abs(m_nuclei[index].x) < 1.5 * fieldWidthUm && std::abs(m_nuclei[index].y) < 1.5 * fieldHeightUm
                && std::abs(x) < 0.5 * fieldWidthUm - kDaughterSeparationUm
                && std::abs(y) < 0.5 * fieldHeightUm - kDaughterSeparationUm)
            {
                inside.push_back(index);
            }
        }
        std::shuffle(inside.begin(), inside.end(), chance);
        const int count = std::uniform_int_distribution<int>(0, 2)(chance);
        const auto now = std::chrono::steady_clock::now();
        const QDateTime wallNow = QDateTime::currentDateTimeUtc();
        for (int index = 0; index < count; ++index)
        {
            const double startMin = std::uniform_real_distribution<double>(2.0, 10.0)(chance);
            const qint64 startMs = static_cast<qint64>(startMin * 60000.0);
            m_divisions.push_back({inside[static_cast<std::size_t>(index)], kPi * unit(chance),
                                   now + std::chrono::milliseconds(startMs)});
            const Nucleus& n = m_nuclei[inside[static_cast<std::size_t>(index)]];
            qInfo().noquote() << QStringLiteral("Dividing Cells: the nucleus at x %1 um, y %2 um, in the field at "
                                                "x %3 um, y %4 um, enters prometaphase at %5")
                                     .arg(n.x, 0, 'f', 1).arg(n.y, 0, 'f', 1)
                                     .arg(fieldWidthUm * std::round(n.x / fieldWidthUm), 0, 'f', 1)
                                     .arg(fieldHeightUm * std::round(n.y / fieldHeightUm), 0, 'f', 1)
                                     .arg(wallNow.addMSecs(startMs).toString(Qt::ISODateWithMs));
        }
        if (count == 0)
        {
            qInfo().noquote() << QStringLiteral("Dividing Cells: no nucleus divides");
        }
    }

    // The nuclei seen at a focus and a stage position. Each is an ellipse of even brightness, seen through
    // the spot of the beads at its defocus, so its edge falls off as an error function over the width of the
    // spot. The brightness is the light of the nucleus over its area, so a condensed plate is brighter.
    void TestPatterns::renderNuclei(double focusUm, double stageXUm, double stageYUm, int roiX, int roiY,
                                    int roiWidth, int roiHeight, std::vector<double>& intensities) const
    {
        std::fill(intensities.begin(), intensities.end(), 4.0);
        const double pixelUm = pixelSizeUm();
        // In micrometers from the zero of the stage: centre, half axes, angle of the first axis and the light
        struct Ellipse
        {
            double x;
            double y;
            double z;
            double a;
            double b;
            double angle;
            double light;
        };
        std::vector<Ellipse> ellipses;
        ellipses.reserve(m_nuclei.size() + m_divisions.size());
        const auto now = std::chrono::steady_clock::now();
        for (std::size_t index = 0; index < m_nuclei.size(); ++index)
        {
            const Nucleus& n = m_nuclei[index];
            const double light = n.brightness * kNucleusRadiusUm * kNucleusRadiusUm;
            const auto division = std::find_if(m_divisions.cbegin(), m_divisions.cend(),
                                               [index](const Division& d) { return d.nucleus == index; });
            const double minutes = division == m_divisions.cend()
                                       ? -1.0
                                       : std::chrono::duration<double, std::ratio<60>>(now - division->start).count();
            if (minutes < 0.0)
            {
                ellipses.push_back({n.x, n.y, n.z, kNucleusRadiusUm, kNucleusRadiusUm, 0.0, light});
                continue;
            }
            // The plate lies across the spindle, and the halves move along it
            const double plateAngle = division->angle + kPi / 2.0;
            const double ux = std::cos(division->angle);
            const double uy = std::sin(division->angle);
            if (minutes < kPrometaphaseMin)
            {
                const double s = minutes / kPrometaphaseMin;
                ellipses.push_back({n.x, n.y, n.z,
                                    kNucleusRadiusUm + s * (kPlateHalfLengthUm - kNucleusRadiusUm),
                                    kNucleusRadiusUm + s * (kPlateHalfWidthUm - kNucleusRadiusUm),
                                    plateAngle, light});
                continue;
            }
            double separation = 0.0;
            double halfLength = kPlateHalfLengthUm;
            double halfWidth = kPlateHalfWidthUm / 2.0;
            if (minutes < kPrometaphaseMin + kAnaphaseMin)
            {
                separation = kAnaphaseSeparationUm * (minutes - kPrometaphaseMin) / kAnaphaseMin;
            }
            else
            {
                const double s = std::min(1.0, (minutes - kPrometaphaseMin - kAnaphaseMin) / kTelophaseMin);
                const double daughterRadius = kNucleusRadiusUm / std::sqrt(2.0);
                separation = kAnaphaseSeparationUm + s * (kDaughterSeparationUm - kAnaphaseSeparationUm);
                halfLength = kPlateHalfLengthUm + s * (daughterRadius - kPlateHalfLengthUm);
                halfWidth += s * (daughterRadius - halfWidth);
            }
            for (const double side : {-0.5, 0.5})
            {
                ellipses.push_back({n.x + side * separation * ux, n.y + side * separation * uy, n.z,
                                    halfLength, halfWidth, plateAngle, light / 2.0});
            }
        }

        for (const Ellipse& e : ellipses)
        {
            const double defocus = (e.z - focusUm) / kRayleighRangeUm;
            const double sigmaUm = kFocusSigma * pixelUm * std::sqrt(1.0 + defocus * defocus);
            const double level = 60.0 * e.light / (e.a * e.b);
            // The ellipse on the sensor; moving the stage by +x um moves the image by -x / pixelSizeUm
            const double centerX = (e.x - stageXUm) / pixelUm + 0.5 * m_sensorWidth;
            const double centerY = (e.y - stageYUm) / pixelUm + 0.5 * m_sensorHeight;
            const int radius = static_cast<int>(std::ceil((std::max(e.a, e.b) + 3.0 * sigmaUm) / pixelUm));
            const int minX = std::max(roiX, static_cast<int>(std::floor(centerX)) - radius);
            const int maxX = std::min(roiX + roiWidth - 1, static_cast<int>(std::floor(centerX)) + radius);
            const int minY = std::max(roiY, static_cast<int>(std::floor(centerY)) - radius);
            const int maxY = std::min(roiY + roiHeight - 1, static_cast<int>(std::floor(centerY)) + radius);
            const double c = std::cos(e.angle);
            const double s = std::sin(e.angle);
            for (int y = minY; y <= maxY; ++y)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    const double dx = (x + 0.5 - centerX) * pixelUm;
                    const double dy = (y + 0.5 - centerY) * pixelUm;
                    const double u = c * dx + s * dy;
                    const double v = -s * dx + c * dy;
                    const double distance = std::hypot(u, v);
                    // The distance to the edge along the ray from the centre
                    const double edge = distance > 0.0
                        ? distance * (1.0 - 1.0 / std::hypot(u / e.a, v / e.b) )
                        : -std::min(e.a, e.b);
                    intensities[static_cast<std::size_t>(y - roiY) * roiWidth + x - roiX]
                        += level * 0.5 * std::erfc(edge / (std::sqrt(2.0) * sigmaUm));
                }
            }
        }
    }
}
