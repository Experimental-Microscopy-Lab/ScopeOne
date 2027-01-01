#pragma once

#include <QJsonValue>
#include <QList>
#include <QString>

#include <algorithm>

namespace scopeone::core
{
    struct OperationParameter
    {
        QString name;
        // string, number, integer or boolean, as in a JSON schema. An integer is never negative.
        QString type;
        // Null when there is none
        QJsonValue defaultValue;
        bool required{false};
        bool positive{false};
        QString description;
    };

    struct OperationDefinition
    {
        QString name;
        QString description;
        QList<OperationParameter> parameters;
    };

    // The functions that Core runs as a sequence of frames and moves, one at a time. Each is a request
    // of the Local API and a tool of the MCP server, which take its parameters from here.
    inline const QList<OperationDefinition>& operationDefinitions()
    {
        const OperationParameter camera{QStringLiteral("cameraId"), QStringLiteral("string"), {}, false, false,
                                        QStringLiteral("Camera, the first camera by default")};
        const OperationParameter xyStage{QStringLiteral("xyStageId"), QStringLiteral("string"), {}, false, false,
                                         QStringLiteral("XY stage, the device of the XYStage role by default")};
        const OperationParameter settle{QStringLiteral("settleMs"), QStringLiteral("integer"), 150, false, false,
                                        QStringLiteral("Wait after each move before a frame is taken, in ms")};
        static const QList<OperationDefinition> list{
            {QStringLiteral("autofocus"),
             QStringLiteral("Sweeps the focus over a range, coarse then fine, and moves to the z of the "
                            "highest normalized variance. Returns to the start z on failure."),
             {camera,
              {QStringLiteral("zStageId"), QStringLiteral("string"), {}, false, false,
               QStringLiteral("Z stage, the device of the Focus role by default")},
              {QStringLiteral("rangeUm"), QStringLiteral("number"), 10.0, false, true,
               QStringLiteral("Width of the coarse sweep around the current z, in um")},
              {QStringLiteral("stepUm"), QStringLiteral("number"), 1.0, false, true,
               QStringLiteral("Coarse step in um. The fine sweep uses a fifth of it")},
              settle,
              {QStringLiteral("regionPx"), QStringLiteral("integer"), 0, false, false,
               QStringLiteral("Side of a square at the image centre the metric is taken in, 0 for the "
                              "whole frame, so that a target brought to the centre is focused")}}},
            {QStringLiteral("calibrate_stage"),
             QStringLiteral("Moves the XY stage in x and in y, from 1 um up to a step that shifts the image "
                            "a quarter of the frame, measures the image shift and writes the pixel size and "
                            "the camera to stage transform into the pixel size preset of the cfg that holds "
                            "for the camera. Needs configure access."),
             {camera, xyStage, settle,
              {QStringLiteral("group"), QStringLiteral("string"), {}, false, false,
               QStringLiteral("Config group, such as the objective, whose current preset a new pixel size "
                              "preset holds for. Without one it holds for the camera alone")},
              {QStringLiteral("preset"), QStringLiteral("string"), {}, false, false,
               QStringLiteral("Name of the pixel size preset, such as Res20x. It renames the preset that "
                              "holds, and names a new one after the group preset or the camera by default")}}},
            {QStringLiteral("center"),
             QStringLiteral("Moves the XY stage so that a pixel of the camera frame comes to the centre. "
                            "Needs calibrate_stage first."),
             {camera, xyStage,
              {QStringLiteral("x"), QStringLiteral("number"), {}, true, false, QStringLiteral("Pixel column")},
              {QStringLiteral("y"), QStringLiteral("number"), {}, true, false, QStringLiteral("Pixel row")}}},
            {QStringLiteral("auto_exposure"),
             QStringLiteral("Sets the exposure so that the 99.9th percentile of the frame comes to a fraction "
                            "of the full scale of the camera, without saturation. Returns to the start "
                            "exposure on failure."),
             {camera,
              {QStringLiteral("target"), QStringLiteral("number"), 0.7, false, true,
               QStringLiteral("Fraction of the full scale for the 99.9th percentile, below 1")},
              {QStringLiteral("maxExposureMs"), QStringLiteral("number"), 1000.0, false, true,
               QStringLiteral("Longest exposure to use, in ms")}}},
            {QStringLiteral("correct_drift"),
             QStringLiteral("Measures the shift of the image from the reference frame of the camera and moves "
                            "the XY stage back. The first run on a camera keeps its frame as the reference. "
                            "Needs calibrate_stage first."),
             {camera, xyStage,
              {QStringLiteral("newReference"), QStringLiteral("boolean"), false, false, false,
               QStringLiteral("Keep the current frame as the new reference and do not move")},
              settle}},
            {QStringLiteral("acquire_background"),
             QStringLiteral("Averages frames of the camera into a 32 bit float TIFF: a dark frame with the "
                            "light sources off, or a flat field with the light as it is."),
             {camera,
              {QStringLiteral("file"), QStringLiteral("string"), {}, true, false,
               QStringLiteral("TIFF file to write")},
              {QStringLiteral("frames"), QStringLiteral("integer"), 20, false, true,
               QStringLiteral("Frames to average")},
              {QStringLiteral("dark"), QStringLiteral("boolean"), false, false, false,
               QStringLiteral("Switch the light sources off for the frames and back on after")}}},
        };
        return list;
    }

    inline const OperationDefinition* findOperation(const QString& name)
    {
        const auto& list = operationDefinitions();
        const auto it = std::find_if(list.begin(), list.end(), [&name](const auto& definition)
        {
            return definition.name == name;
        });
        return it == list.end() ? nullptr : &*it;
    }
}
