#pragma once

#include <QFutureWatcher>
#include <QJsonObject>
#include <QWidget>
#include <functional>

class QComboBox;
class QPlainTextEdit;
class QCheckBox;
class QDoubleSpinBox;
class QLineEdit;
class QLabel;
class QMediaPlayer;
class QPushButton;
class QShowEvent;
class QSpinBox;

namespace ez {

class TaskScheduler;
namespace ui { class EngineCompatibilityActions; }

class SynthesisPanel final : public QWidget {
    Q_OBJECT
public:
    SynthesisPanel(QString root, TaskScheduler &scheduler, std::function<QString()> launcher,
                   QWidget *parent = nullptr);
    ~SynthesisPanel() override;
    void importVoice(QJsonObject defaults = {});
    void playAudio(const QString &path);
    void loadRequest(const QJsonObject &request);
    void refreshVoices(const QString &selected = {});
    void refreshEngineSelection();
    bool importing() const { return importing_; }

signals:
    void viewBatchRequested(const QString &batch);
    void engineDetailsRequested();
    void engineRecheckRequested();
    void engineSwitchRequested();
    void engineAdaptationRequested();

private:
    void showEvent(QShowEvent *event) override;
    void generate();
    void resetAudio();
    void refreshSubmission();
    void refreshVoiceCompatibility();
    void updateGenerateButton();
    void receiveAudio(const QString &id, const QJsonObject &result);
    void applyVoiceDefaults();
    void applySynthesisOptions(const QJsonObject &options);
    void saveVoiceDefaults();
    QJsonObject selectedVoiceSettings() const;
    QJsonObject synthesisOptions() const;

    QString root_;
    TaskScheduler &scheduler_;
    std::function<QString()> launcher_;
    QFutureWatcher<QJsonObject> importer_;
    QFutureWatcher<QString> exporter_;
    bool importing_ = false;
    QComboBox *family_ = nullptr;
    QComboBox *voices_ = nullptr;
    QComboBox *language_ = nullptr;
    QPlainTextEdit *text_ = nullptr;
    QCheckBox *batch_ = nullptr;
    QPushButton *advanced_ = nullptr;
    QPushButton *saveDefaults_ = nullptr;
    QComboBox *split_ = nullptr;
    QDoubleSpinBox *speed_ = nullptr;
    QSpinBox *topK_ = nullptr;
    QDoubleSpinBox *topP_ = nullptr;
    QDoubleSpinBox *temperature_ = nullptr;
    QLineEdit *seed_ = nullptr;
    QLabel *status_ = nullptr;
    QLabel *compatibilityStatus_ = nullptr;
    QLabel *lineCount_ = nullptr;
    ui::EngineCompatibilityActions *compatibilityActions_ = nullptr;
    QPushButton *generate_ = nullptr;
    QLabel *batchSummary_ = nullptr;
    QPushButton *viewBatch_ = nullptr;
    QMediaPlayer *player_ = nullptr;
    QWidget *outputActions_ = nullptr;
    QPushButton *play_ = nullptr;
    QPushButton *export_ = nullptr;
    QPushButton *folder_ = nullptr;
    QString audio_;
    QString submittedBatch_;
    QString submittedJob_;
    QString rememberedVoice_;
    QString rememberedFamily_;
    QString voiceIssue_;
};

}
