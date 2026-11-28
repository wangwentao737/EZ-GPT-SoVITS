#pragma once

#include <QString>
#include <QList>
#include <QMap>
#include <QWidget>
#include <functional>

class QAbstractButton;
class QAction;
class QComboBox;
class QHBoxLayout;
class QIcon;
class QLabel;
class QPushButton;
class QTableWidget;
class QVBoxLayout;

namespace ez { enum class CompatibilityAction; }

namespace ez::ui {

enum class Theme { Dark, Light };
enum class PageSymbol { Home, Synthesis, Training, Library, History, Settings };

void localizeStandardControls();
void prepareTaskbarWindow(QWidget &window);
void applyTheme(Theme theme);
QIcon navigationIcon(PageSymbol symbol);
QLabel *hint(const QString &text, QWidget *parent);
QLabel *sectionTitle(const QString &text, QWidget *parent);
QHBoxLayout *pageHeader(QVBoxLayout *layout, QWidget *page, const QString &title);
void fitComboBox(QComboBox *box, int minimumCharacters);
void styleTable(QTableWidget *table);
void styleTaskStatus(QTableWidget *table, int column);
int selectedRow(const QTableWidget *table);
void enableRowMenu(QTableWidget *table, const QList<QAbstractButton *> &buttons,
                   const QList<QAction *> &actions = {});
class EngineCompatibilityActions final : public QWidget {
public:
    EngineCompatibilityActions(QWidget *parent, const std::function<void()> &details,
        const std::function<void()> &recheck, const std::function<void()> &switchPack,
        const std::function<void()> &adapt);
    void showAction(CompatibilityAction action);

private:
    QMap<CompatibilityAction, QPushButton *> buttons_;
};

}
