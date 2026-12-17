#pragma once

#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <chrono>
#include <vector>

namespace example_camera
{
    enum class TestPattern
    {
        MovingSpot,
        Gradient,
        Hologram,
        RedBloodCells,
        FluorescentBeads,
        IscatLanding,
        BrownianParticles,
        Beads3D,
        UsafTarget,
        DividingCells
    };

    QStringList testPatternNames();
    QString testPatternName(TestPattern pattern);
    bool testPatternFromName(const QString& name, TestPattern& pattern);

    // The scenes the example camera can look at. A real driver reads its images from the vendor SDK
    // instead. The scenes are laid out once for the size of the sensor and read from any thread.
    class TestPatterns
    {
    public:
        TestPatterns(int sensorWidth, int sensorHeight);

        // The light on each pixel of the region, on a scale where 255 fills an 8-bit camera at the
        // default exposure. Moving scenes advance with the frame index, and a scene in three
        // dimensions is seen at the focus and stage positions in micrometers.
        void render(TestPattern pattern,
                    quint64 frameIndex,
                    double focusUm,
                    double stageXUm,
                    double stageYUm,
                    int roiX,
                    int roiY,
                    int roiWidth,
                    int roiHeight,
                    std::vector<double>& intensities) const;

    private:
        void layOutBloodCells();
        void layOutBeads();
        void layOutLanding();
        void layOutBrownian();
        void layOutBeads3D();
        void layOutUsafTarget();
        void layOutNuclei();
        void renderLanding(quint64 frameIndex, int roiX, int roiY, int roiWidth, int roiHeight,
                           std::vector<double>& intensities) const;
        void renderBrownian(quint64 frameIndex, int roiX, int roiY, int roiWidth, int roiHeight,
                            std::vector<double>& intensities) const;
        void renderBeads3D(double focusUm, double stageXUm, double stageYUm, int roiX, int roiY,
                           int roiWidth, int roiHeight, std::vector<double>& intensities) const;
        void renderUsafTarget(double focusUm, double stageXUm, double stageYUm, int roiX, int roiY,
                              int roiWidth, int roiHeight, std::vector<double>& intensities) const;
        void renderNuclei(double focusUm, double stageXUm, double stageYUm, int roiX, int roiY,
                          int roiWidth, int roiHeight, std::vector<double>& intensities) const;

        struct Landing
        {
            quint64 frame;
            quint64 dwell;
            double x;
            double y;
            double contrast;
        };

        int m_sensorWidth;
        int m_sensorHeight;
        std::vector<float> m_cellAmplitude;
        std::vector<float> m_cellPhase;
        std::vector<float> m_beads;
        std::vector<float> m_glass;
        std::vector<Landing> m_landings;
        // The positions of each diffusing particle at every frame of one period, x and y in turn
        std::vector<float> m_walks;
        std::vector<float> m_walkBrightness;
        struct Bead3D
        {
            double x;
            double y;
            double z;
            double brightness;
        };
        std::vector<Bead3D> m_beads3D;
        // The chrome bars of the resolution target, in micrometers from the zero of the stage
        struct Bar
        {
            double left;
            double top;
            double right;
            double bottom;
        };
        std::vector<Bar> m_usafBars;
        // Cell nuclei in micrometers from the zero of the stage, some of which divide once
        struct Nucleus
        {
            double x;
            double y;
            double z;
            double brightness;
        };
        std::vector<Nucleus> m_nuclei;
        struct Division
        {
            std::size_t nucleus;
            // The spindle axis, the direction the halves move apart, in radians
            double angle;
            // When the nucleus enters prometaphase
            std::chrono::steady_clock::time_point start;
        };
        std::vector<Division> m_divisions;
    };
}
