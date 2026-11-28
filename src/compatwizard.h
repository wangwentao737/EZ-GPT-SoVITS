#pragma once

#include <QString>
#include <memory>

class QWizard;

namespace ez::adaptation {

std::unique_ptr<QWizard> createCompatibilityWizard(const QString &directory = {}, const QString &baseline = {},
                                                   const QString &workspaceConnection = {});

}
