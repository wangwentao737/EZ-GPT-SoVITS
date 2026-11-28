#include "ui.h"
#include "compatibility.h"

#include <windows.h>

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QHeaderView>
#include <QIcon>
#include <QLabel>
#include <QLibraryInfo>
#include <QMap>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QRegion>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QStyleHints>
#include <QTableWidget>
#include <QTranslator>
#include <QVBoxLayout>
#include <functional>

namespace ez::ui {
namespace {

class TableRowMenu final : public QObject {
public:
    TableRowMenu(QTableWidget *table, const QList<QAbstractButton *> &buttons, const QList<QAction *> &actions)
        : QObject(table), table_(table), buttons_(buttons), actions_(actions)
    {
        table_->installEventFilter(this);
        table_->viewport()->installEventFilter(this);
    }

private:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() != QEvent::ContextMenu)
            return QObject::eventFilter(watched, event);

        auto *context = static_cast<QContextMenuEvent *>(event);
        const auto keyboard = context->reason() == QContextMenuEvent::Keyboard;
        const auto index = keyboard ? table_->currentIndex()
            : table_->indexAt(table_->viewport()->mapFromGlobal(context->globalPos()));
        if (!index.isValid())
            return true;

        table_->setCurrentCell(index.row(), index.column(), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        const QPersistentModelIndex selected(index);
        QMenu menu(table_);
        QMap<QAction *, std::function<void()>> operations;
        for (auto *button : buttons_) {
            if (button->isEnabled() && button->isVisible()) {
                const QPointer<QAbstractButton> control(button);
                operations.insert(menu.addAction(button->text()), [control] {
                    if (control && control->isEnabled() && control->isVisible())
                        control->click();
                });
            }
        }
        for (auto *action : actions_) {
            if (action->isEnabled() && action->isVisible()) {
                const QPointer<QAction> control(action);
                operations.insert(menu.addAction(action->text()), [control] {
                    if (control && control->isEnabled())
                        control->trigger();
                });
            }
        }
        if (operations.isEmpty())
            return true;

        // A background refresh can rebuild the table while the menu is open.
        connect(table_->model(), &QAbstractItemModel::rowsAboutToBeRemoved, &menu, &QMenu::close);
        connect(table_->model(), &QAbstractItemModel::modelAboutToBeReset, &menu, &QMenu::close);
        if (keyboard)
            table_->scrollTo(index);
        const auto anchor = keyboard ? table_->viewport()->mapToGlobal(table_->visualRect(index).bottomLeft())
                                     : context->globalPos();
        const auto chosen = menu.exec(anchor);
        const auto operation = operations.constFind(chosen);
        if (operation != operations.cend() && selected.isValid() && selectedRow(table_) == selected.row())
            operation.value()();
        return true;
    }

    QTableWidget *table_;
    QList<QAbstractButton *> buttons_;
    QList<QAction *> actions_;
};

}

namespace {

constexpr int popupRadius = 10;

class PopupPresentation final : public QObject {
public:
    explicit PopupPresentation(QWidget &popup)
        : QObject(&popup), popup_(popup), opacity_(&popup, "windowOpacity")
    {
        opacity_.setDuration(150);
        opacity_.setStartValue(0.42);
        opacity_.setEndValue(1.0);
        opacity_.setEasingCurve(QEasingCurve::OutCubic);
        popup_.installEventFilter(this);
    }

private:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        switch (event->type()) {
        case QEvent::Resize:
            updateOutline();
            break;
        case QEvent::Show:
            updateOutline();
            if (QApplication::platformName() == "windows") {
                BOOL enabled = FALSE;
                if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) && enabled)
                    opacity_.start();
            }
            break;
        case QEvent::Hide:
            opacity_.stop();
            popup_.setWindowOpacity(1.0);
            break;
        default:
            break;
        }
        return QObject::eventFilter(watched, event);
    }

    void updateOutline()
    {
        QPainterPath shape;
        shape.addRoundedRect(QRectF(popup_.rect()), popupRadius, popupRadius);
        popup_.setMask(QRegion(shape.toFillPolygon().toPolygon()));
    }

    QWidget &popup_;
    QPropertyAnimation opacity_;
};

class PopupPolish final : public QObject {
public:
    using QObject::QObject;

private:
    bool eventFilter(QObject *object, QEvent *event) override
    {
        if (event->type() == QEvent::Polish) {
            if (auto *menu = qobject_cast<QMenu *>(object))
                decorate(*menu);
        } else if (event->type() == QEvent::Show) {
            if (auto *combo = qobject_cast<QComboBox *>(object))
                decorate(*combo->view()->window());
        }
        return QObject::eventFilter(object, event);
    }

    static void decorate(QWidget &popup)
    {
        if (popup.windowType() != Qt::Popup || popup.property("popupSurface").toBool())
            return;
        popup.setProperty("popupSurface", true);
        popup.setAttribute(Qt::WA_StyledBackground);
        if (popup.testAttribute(Qt::WA_WState_Polished)) {
            popup.style()->unpolish(&popup);
            popup.style()->polish(&popup);
        }
        new PopupPresentation(popup);
    }
};

using Colors = QMap<QString, QString>;
const Colors &themeColors(Theme theme)
{
    static const Colors dark{
        {"canvas", "#10181f"}, {"rail", "#0c141a"}, {"surface", "#17232b"}, {"field", "#121d25"},
        {"line", "#293b47"}, {"text", "#edf4f6"}, {"muted", "#a7b9c4"}, {"disabled", "#80929f"},
        {"button", "#1d2b35"}, {"hover", "#273c47"}, {"pressed", "#1b3038"}, {"scroll", "#526a78"},
        {"accent", "#85e2cc"}, {"accentHover", "#a3ebda"}, {"accentInk", "#112b25"},
        {"wash", "#193430"}, {"washInk", "#b8ebdf"}, {"selection", "#265650"}, {"selectionInk", "#f0fffc"},
        {"focus", "#79d7c2"}, {"success", "#93e4ba"}, {"danger", "#ffb5ad"},
    };
    static const Colors light{
        {"canvas", "#f3f7f7"}, {"rail", "#e8eff0"}, {"surface", "#ffffff"}, {"field", "#ffffff"},
        {"line", "#c8d7d9"}, {"text", "#192c34"}, {"muted", "#4c6370"}, {"disabled", "#657782"},
        {"button", "#edf3f4"}, {"hover", "#dfecee"}, {"pressed", "#d3e6e7"}, {"scroll", "#829ba4"},
        {"accent", "#0f7467"}, {"accentHover", "#0b6257"}, {"accentInk", "#ffffff"},
        {"wash", "#dff1ed"}, {"washInk", "#185b50"}, {"selection", "#cdebe5"}, {"selectionInk", "#153d35"},
        {"focus", "#176e63"}, {"success", "#196346"}, {"danger", "#9e3028"},
    };
    return theme == Theme::Light ? light : dark;
}

Theme activeTheme = Theme::Dark;

class TaskStatusDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem *option, const QModelIndex &index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        const auto state = index.data(Qt::UserRole).toString();
        const auto &colors = themeColors(activeTheme);
        if (state == "succeeded")
            option->palette.setColor(QPalette::Text, QColor(colors.value("success")));
        else if (state == "failed" || state == "interrupted")
            option->palette.setColor(QPalette::Text, QColor(colors.value("danger")));
    }
};

QString stylesheet(const Colors &colors)
{
    auto style = QStringLiteral(R"STYLE(
        QWidget {
            color: @text@;
            font-family: "Segoe UI", "Microsoft YaHei UI";
            font-size: 14px;
        }
        QWidget#workspace, QWidget#settingsBody, QDialog { background: @canvas@; }
        QWidget#sidebar { background: @rail@; border-right: 1px solid @line@; }
        QLabel#brand { font-size: 16px; font-weight: 700; }
        QLabel#version, QLabel#muted { color: @muted@; }
        QLabel#version { font-size: 12px; }
        QLabel#heading { font-size: 29px; font-weight: 700; }
        QLabel#sectionTitle { font-size: 16px; font-weight: 600; }
        QLabel#fieldLabel { color: @muted@; font-size: 13px; font-weight: 600; }
        QLabel#emptyState {
            color: @muted@;
            background: @surface@;
            border: 1px solid @line@;
            border-radius: 12px;
            padding: 20px;
        }
        QLabel#engineState, QLabel#stageHint {
            color: @washInk@;
            background: @wash@;
            border-radius: 8px;
            padding: 8px 11px;
        }
        QLabel#statusLine { color: @muted@; border-top: 1px solid @line@; padding-top: 7px; }
        QWidget#card, QWidget#toolbar {
            background: @surface@;
            border: 1px solid @line@;
            border-radius: 12px;
        }
        QListWidget#navigation { background: transparent; border: 0; outline: none; }
        QListWidget#navigation::item {
            border-left: 3px solid transparent;
            border-radius: 7px;
            padding: 8px 12px;
            min-height: 24px;
            margin: 2px 0;
        }
        QListWidget#navigation::item:hover { background: @hover@; }
        QListWidget#navigation::item:selected {
            color: @washInk@;
            background: @wash@;
            border-left: 3px solid @accent@;
            font-weight: 600;
        }
        QListWidget#navigation::item:focus { outline: none; }
        QTabWidget::pane, QScrollArea { border: 0; }
        QPushButton, QComboBox, QLineEdit, QSpinBox, QDoubleSpinBox {
            border: 1px solid @line@;
            border-radius: 7px;
            padding: 5px 9px;
            min-height: 21px;
        }
        QPushButton { background: @button@; font-weight: 600; }
        QPushButton:hover { background: @hover@; }
        QPushButton:pressed, QPushButton:checked { background: @pressed@; color: @washInk@; }
        QPushButton#quiet { background: transparent; border-color: transparent; }
        QPushButton#quiet:hover, QPushButton#quiet:checked { background: @hover@; }
        QPushButton#quiet:focus { border-color: @focus@; }
        QPushButton[menuButton="true"] { padding-right: 24px; }
        QPushButton[menuButton="true"]::menu-indicator {
            image: url(:/controls/chevron-down.png);
            width: 9px; height: 6px; subcontrol-origin: padding;
            subcontrol-position: center right; right: 9px;
        }
        QPushButton:disabled, QComboBox:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled {
            background: @field@; border-color: @line@; color: @disabled@;
        }
        QPushButton#quiet:disabled { background: transparent; border-color: transparent; color: @disabled@; }
        QPushButton#primary {
            background: @accent@; color: @accentInk@; border-color: @accent@; font-weight: 700;
        }
        QPushButton#primary:hover { background: @accentHover@; border-color: @accentHover@; }
        QPushButton#primary:disabled { background: @canvas@; border-color: @line@; color: @disabled@; }
        QComboBox, QLineEdit, QSpinBox, QDoubleSpinBox, QPlainTextEdit {
            background: @field@;
            selection-background-color: @selection@;
            selection-color: @selectionInk@;
        }
        QComboBox { padding-right: 23px; combobox-popup: 0; combobox-list-mousetracking: 1; }
        QComboBox::drop-down { border: 0; width: 22px; }
        QComboBox::down-arrow { image: url(:/controls/chevron-down.png); width: 11px; height: 8px; }
        QComboBox QAbstractItemView {
            background: transparent;
            border: 0;
            padding: 4px;
            outline: 0;
        }
        QComboBox QAbstractItemView::item { min-height: 28px; padding: 0 6px; border-radius: 5px; }
        QComboBox QAbstractItemView::item:hover:!selected { background: @hover@; }
        QComboBox QAbstractItemView::item:selected { background: @selection@; color: @selectionInk@; }
        QSpinBox, QDoubleSpinBox { padding-right: 24px; }
        QAbstractSpinBox QLineEdit { border: 0; padding: 0; min-height: 0; background: transparent; }
        QSpinBox::up-button, QSpinBox::down-button, QDoubleSpinBox::up-button, QDoubleSpinBox::down-button {
            border: 0; width: 21px;
        }
        QSpinBox::up-arrow, QDoubleSpinBox::up-arrow {
            image: url(:/controls/chevron-up.png); width: 9px; height: 6px;
        }
        QSpinBox::down-arrow, QDoubleSpinBox::down-arrow {
            image: url(:/controls/chevron-down.png); width: 9px; height: 6px;
        }
        QPlainTextEdit {
            border: 1px solid @line@;
            border-radius: 8px;
            padding: 9px;
        }
        QPlainTextEdit#scriptEditor { font-size: 17px; padding: 13px; }
        QLineEdit[readOnly="true"] { color: @muted@; }
        QPushButton:focus, QComboBox:focus, QLineEdit:focus, QPlainTextEdit:focus,
        QSpinBox:focus, QDoubleSpinBox:focus { border-color: @focus@; }
        QCheckBox { spacing: 6px; }
        QCheckBox::indicator {
            background: @field@;
            border: 1px solid @scroll@;
            border-radius: 4px;
            width: 14px;
            height: 14px;
        }
        QCheckBox::indicator:checked { background: #29675d; image: url(:/controls/checkmark.png); }
        QCheckBox::indicator:focus { border-color: @focus@; }
        QTableWidget {
            background: @surface@;
            alternate-background-color: @canvas@;
            selection-background-color: @selection@;
            selection-color: @selectionInk@;
            border: 1px solid @line@;
            border-radius: 8px;
            gridline-color: @line@;
        }
        QTableWidget::item { padding: 0 7px; }
        QTableWidget::item:hover:!selected { background: @hover@; }
        QTableWidget::item:selected { background: @selection@; color: @selectionInk@; }
        QHeaderView { background: @surface@; }
        QHeaderView::section {
            background: @surface@;
            color: @muted@;
            border: 0;
            border-bottom: 1px solid @line@;
            padding: 8px 10px;
            font-weight: 600;
        }
        QFrame[popupSurface="true"], QMenu {
            background: @surface@;
            border: 1px solid @line@;
            border-radius: @popupRadius@px;
        }
        QMenu { padding: 5px; }
        QMenu::item { padding: 6px 20px; border-radius: 5px; }
        QMenu::item:selected { background: @selection@; color: @selectionInk@; }
        QScrollBar:vertical { background: @canvas@; width: 10px; margin: 0; }
        QScrollBar:horizontal { background: @canvas@; height: 10px; margin: 0; }
        QScrollBar::handle { background: @scroll@; border-radius: 4px; min-height: 24px; min-width: 24px; }
        QScrollBar::add-line, QScrollBar::sub-line { height: 0; width: 0; }
        QToolTip { background: @surface@; color: @text@; border: 1px solid @line@; padding: 5px; }
    )STYLE");
    for (auto item = colors.cbegin(); item != colors.cend(); ++item)
        style.replace('@' + item.key() + '@', item.value());
    style.replace("@popupRadius@", QString::number(popupRadius));
    return style;
}

}

void localizeStandardControls()
{
    auto *translator = new QTranslator(qApp);
    if (translator->load(QStringLiteral("qt_zh_CN"), QLibraryInfo::path(QLibraryInfo::TranslationsPath)))
        qApp->installTranslator(translator);
    else
        delete translator;
}

void prepareTaskbarWindow(QWidget &window)
{
    const QIcon icon(QStringLiteral(":/branding/app-icon.ico"));
    if (!icon.isNull())
        window.setWindowIcon(icon);
    if (QApplication::platformName() != "windows")
        return;

    // Apply the shell style before the first Show so Explorer sees a taskbar window.
    const auto handle = reinterpret_cast<HWND>(window.winId());
    const auto styles = GetWindowLongPtrW(handle, GWL_EXSTYLE);
    const auto taskbarStyle = (styles | WS_EX_APPWINDOW) & ~LONG_PTR(WS_EX_TOOLWINDOW);
    if (styles != taskbarStyle) {
        SetWindowLongPtrW(handle, GWL_EXSTYLE, taskbarStyle);
        SetWindowPos(handle, nullptr, 0, 0, 0, 0,
            SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void applyTheme(Theme theme)
{
    static QPointer<PopupPolish> popupPolish;
    if (!popupPolish) {
        popupPolish = new PopupPolish(qApp);
        qApp->installEventFilter(popupPolish);
    }
    // The custom fade keeps the popup geometry and keyboard/mouse handling intact.
    QApplication::setEffectEnabled(Qt::UI_AnimateCombo, false);
    QApplication::setEffectEnabled(Qt::UI_AnimateMenu, false);
    activeTheme = theme;
    const auto &colors = themeColors(theme);
    QPalette palette;
    const auto role = [&](QPalette::ColorRole role, const QString &name) {
        palette.setColor(role, QColor(colors.value(name)));
    };
    role(QPalette::Window, "canvas");
    role(QPalette::Base, "field");
    role(QPalette::AlternateBase, "canvas");
    role(QPalette::Button, "button");
    role(QPalette::WindowText, "text");
    role(QPalette::Text, "text");
    role(QPalette::ButtonText, "text");
    role(QPalette::PlaceholderText, "muted");
    role(QPalette::Highlight, "selection");
    role(QPalette::HighlightedText, "selectionInk");
    role(QPalette::ToolTipBase, "surface");
    role(QPalette::ToolTipText, "text");
    role(QPalette::Link, "success");
    for (const auto text : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
        palette.setColor(QPalette::Disabled, text, QColor(colors.value("disabled")));
    qApp->styleHints()->setColorScheme(theme == Theme::Light ? Qt::ColorScheme::Light : Qt::ColorScheme::Dark);
    qApp->setPalette(palette);
    qApp->setStyleSheet(stylesheet(colors));
}

QIcon navigationIcon(PageSymbol symbol)
{
    QPixmap pixmap(36, 36);
    pixmap.setDevicePixelRatio(2);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(QColor("#5e9794"), 1.45, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    switch (symbol) {
    case PageSymbol::Home:
        painter.drawPolyline(QPolygonF{{2, 8}, {9, 2.5}, {16, 8}});
        painter.drawPolyline(QPolygonF{{4, 7}, {4, 15.5}, {14, 15.5}, {14, 7}});
        break;
    case PageSymbol::Synthesis:
        painter.drawPolyline(QPolygonF{{2, 9}, {4.5, 9}, {6.5, 4}, {9, 14}, {11.5, 5.5}, {13.5, 9}, {16, 9}});
        break;
    case PageSymbol::Training:
        painter.drawLine(QPointF(4, 14.5), QPointF(4, 10));
        painter.drawLine(QPointF(9, 14.5), QPointF(9, 7));
        painter.drawLine(QPointF(14, 14.5), QPointF(14, 3.5));
        painter.drawLine(QPointF(2, 15.5), QPointF(16, 15.5));
        break;
    case PageSymbol::Library:
        painter.drawPolygon(QPolygonF{{2.5, 4.5}, {7, 4.5}, {9, 6.5}, {15.5, 6.5}, {15.5, 14}, {2.5, 14}});
        break;
    case PageSymbol::History:
        painter.drawEllipse(QRectF(2.5, 2.5, 13, 13));
        painter.drawPolyline(QPolygonF{{9, 5}, {9, 9}, {12, 10.5}});
        break;
    case PageSymbol::Settings:
        painter.drawLine(QPointF(2.5, 5), QPointF(15.5, 5));
        painter.drawLine(QPointF(2.5, 12.5), QPointF(15.5, 12.5));
        painter.setBrush(QColor("#5e9794"));
        painter.drawEllipse(QPointF(6, 5), 1.7, 1.7);
        painter.drawEllipse(QPointF(12, 12.5), 1.7, 1.7);
        break;
    }
    painter.end();
    return QIcon(pixmap);
}

QLabel *hint(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setObjectName("muted");
    label->setWordWrap(true);
    label->setTextFormat(Qt::PlainText);
    return label;
}

QLabel *sectionTitle(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setObjectName("sectionTitle");
    return label;
}

QHBoxLayout *pageHeader(QVBoxLayout *layout, QWidget *page, const QString &title)
{
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);
    auto *heading = new QLabel(title, page);
    heading->setObjectName("heading");
    auto *row = new QHBoxLayout;
    row->addWidget(heading, 1);
    layout->addLayout(row);
    return row;
}

void fitComboBox(QComboBox *box, int minimumCharacters)
{
    box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    box->setMinimumContentsLength(minimumCharacters);
    box->view()->setTextElideMode(Qt::ElideRight);
}

void styleTable(QTableWidget *table)
{
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    table->setMouseTracking(true);
    table->setShowGrid(false);
    table->verticalHeader()->hide();
    table->verticalHeader()->setDefaultSectionSize(36);
    table->horizontalHeader()->setHighlightSections(false);
    table->setTextElideMode(Qt::ElideRight);
    table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
}

void styleTaskStatus(QTableWidget *table, int column)
{
    table->setItemDelegateForColumn(column, new TaskStatusDelegate(table));
}

int selectedRow(const QTableWidget *table)
{
    const auto rows = table->selectionModel()->selectedRows();
    return rows.isEmpty() ? -1 : rows.constFirst().row();
}

void enableRowMenu(QTableWidget *table, const QList<QAbstractButton *> &buttons,
                   const QList<QAction *> &actions)
{
    new TableRowMenu(table, buttons, actions);
}

EngineCompatibilityActions::EngineCompatibilityActions(QWidget *parent, const std::function<void()> &details,
    const std::function<void()> &recheck, const std::function<void()> &switchPack, const std::function<void()> &adapt)
    : QWidget(parent)
{
    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    const auto add = [this, row](CompatibilityAction type, const QString &label, const std::function<void()> &action) {
        auto *button = new QPushButton(label, this);
        buttons_.insert(type, button);
        row->addWidget(button);
        connect(button, &QPushButton::clicked, this, action);
    };
    add(CompatibilityAction::Details, QStringLiteral("查看引擎详情"), details);
    add(CompatibilityAction::Recheck, QStringLiteral("重新检测"), recheck);
    add(CompatibilityAction::SwitchPackage, QStringLiteral("切换整合包"), switchPack);
    add(CompatibilityAction::Adapt, QStringLiteral("打开适配向导"), adapt);
    row->addStretch();
    showAction(CompatibilityAction::None);
}

void EngineCompatibilityActions::showAction(CompatibilityAction action)
{
    for (auto item = buttons_.cbegin(); item != buttons_.cend(); ++item)
        item.value()->setVisible(item.key() == action);
    setVisible(action != CompatibilityAction::None);
}

}
