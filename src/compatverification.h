#pragma once

#include "compatibility.h"

namespace ez {

struct CompatibilityTestEvidence {
    CompatibilityTestList test;
    QJsonArray passed;
    QJsonArray failed;
};

bool validArchivedWave(const QString &path, const QJsonObject &receipt);
CompatibilityTestEvidence readCompatibilityTestEvidence(const QString &manifestPath);

}
