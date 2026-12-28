// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ui/AirSettingsDialog.hpp"

#include <QAbstractItemView>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScreen>
#include <QScrollBar>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace tapeloop::ui {
namespace {

// What OBS's own media and image sources offer to open.
constexpr auto kVideoPatterns = "*.mp4 *.m4v *.ts *.mov *.mxf *.flv *.mkv *.avi *.gif *.webm";
#ifdef _WIN32
constexpr auto kImagePatterns = "*.bmp *.tga *.png *.jpeg *.jpg *.jxr *.gif *.psd *.webp";
#else
constexpr auto kImagePatterns = "*.bmp *.tga *.png *.jpeg *.jpg *.gif *.psd *.webp";
#endif
// As OBS's own transition duration box.
constexpr int kDurationStep = 50;
// Shows the names OBS gives its audio sources, marked as not found, to the end.
constexpr int kAudioSourceWidth = 40;

// Opens as wide as its entries, up to the screen. Qt does that by itself only in some styles,
// and not in the ones of Windows.
class WideList : public QComboBox {
public:
	using QComboBox::QComboBox;

	void showPopup() override
	{
		QWidget *opened = view()->window();
		const QMargins frame = opened->contentsMargins();
		const int width = view()->sizeHintForColumn(0) + 2 * view()->frameWidth() +
				  view()->verticalScrollBar()->sizeHint().width() + frame.left() + frame.right();
		opened->setMinimumWidth(std::min(width, screen()->availableGeometry().width()));
		QComboBox::showPopup();
	}
};

QString filter(const QString &label, const char *patterns)
{
	return QStringLiteral("%1 (%2)").arg(label, QString::fromLatin1(patterns));
}

void addTransitions(QComboBox &combo, const std::string &picked, const std::vector<std::string> &transitions,
		    const TextLookup &text)
{
	combo.addItem(text("AirSettings.Fade"), QString());
	QStringList names;
	for (const std::string &name : transitions) {
		if (!name.empty()) {
			names.append(QString::fromStdString(name));
		}
	}
	std::stable_sort(names.begin(), names.end(), [](const QString &left, const QString &right) {
		return left.compare(right, Qt::CaseInsensitive) < 0;
	});
	for (const QString &name : names) {
		combo.addItem(name, name);
	}
	if (picked.empty()) {
		return;
	}
	const QString name = QString::fromStdString(picked);
	if (!names.contains(name)) {
		combo.addItem(text("AirSettings.MissingTransition").arg(name), name);
	}
	combo.setCurrentIndex(combo.findData(name));
}

// Rich text, for Qt to wrap a long name, and escaped, for a name with markup to show as it is.
QString toolTipOf(const QString &shown)
{
	return shown.isEmpty() ? QString()
			       : "<p style=\"white-space: pre-wrap\">" + breakLongWords(shown).toHtmlEscaped() + "</p>";
}

} // namespace

AirSettingsDialog::AirSettingsDialog(const AirSettings &current, const std::vector<std::string> &transitions,
				     const TextLookup &text, const ReplayAudioOptions &audio, QWidget *parent)
	: QDialog(parent),
	  videoFilters_{filter(text("AirSettings.VideoFiles"), kVideoPatterns),
			filter(text("AirSettings.AllFiles"), "*")},
	  imageFilters_{filter(text("AirSettings.ImageFiles"), kImagePatterns),
			filter(text("AirSettings.AllFiles"), "*")}
{
	setWindowTitle(text("AirSettings.Title"));

	auto *layout = new QVBoxLayout(this);
	layout->addWidget(addPart(intro_, QStringLiteral("intro"), text("AirSettings.OnAir"), text("AirSettings.Intro"),
				  current.intro, current.into, transitions, text));
	layout->addWidget(addPart(outro_, QStringLiteral("outro"), text("AirSettings.BackToLive"),
				  text("AirSettings.Outro"), current.outro, current.back, transitions, text));
	layout->addWidget(addReplayAudio(audio, text));
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
	connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	layout->addWidget(buttons);
}

QGroupBox *AirSettingsDialog::addPart(Part &part, const QString &name, const QString &title, const QString &kindLabel,
				      const AirMedia &media, const AirTransition &transition,
				      const std::vector<std::string> &transitions, const TextLookup &text)
{
	auto *box = new QGroupBox(title, this);

	part.kind = new QComboBox(box);
	part.kind->setObjectName(name + "Kind");
	part.kind->addItem(text("AirSettings.None"), static_cast<int>(AirMediaKind::None));
	part.kind->addItem(text("AirSettings.Video"), static_cast<int>(AirMediaKind::Video));
	part.kind->addItem(text("AirSettings.Image"), static_cast<int>(AirMediaKind::Image));
	part.kind->setCurrentIndex(part.kind->findData(static_cast<int>(media.kind)));

	part.path = new QLineEdit(QString::fromStdString(media.path), box);
	part.path->setObjectName(name + "File");
	part.browse = new QPushButton(text("AirSettings.Browse"), box);
	part.browse->setObjectName(name + "Browse");

	part.imageTime = new QDoubleSpinBox(box);
	part.imageTime->setObjectName(name + "ImageTime");
	part.imageTime->setDecimals(1);
	part.imageTime->setSingleStep(0.5);
	part.imageTime->setRange(std::chrono::duration<double>(kMinImageTime).count(),
				 std::chrono::duration<double>(kMaxImageTime).count());
	part.imageTime->setSuffix(text("Dock.SecondsSuffix"));
	part.imageTime->setValue(std::chrono::duration<double>(media.imageTime).count());
	part.savedImageTime = media.imageTime;
	part.shownImageTime = std::chrono::milliseconds(std::lround(part.imageTime->value() * 1000));

	part.transition = new QComboBox(box);
	part.transition->setObjectName(name + "Transition");
	addTransitions(*part.transition, transition.name, transitions, text);

	part.duration = new QSpinBox(box);
	part.duration->setObjectName(name + "Duration");
	part.duration->setRange(static_cast<int>(kMinAirTransition.count()),
				static_cast<int>(kMaxAirTransition.count()));
	part.duration->setSingleStep(kDurationStep);
	part.duration->setSuffix(text("AirSettings.MillisecondsSuffix"));
	part.duration->setValue(static_cast<int>(transition.duration.count()));

	const auto followKind = [&part] {
		const auto kind = static_cast<AirMediaKind>(part.kind->currentData().toInt());
		part.path->setEnabled(kind != AirMediaKind::None);
		part.browse->setEnabled(kind != AirMediaKind::None);
		part.imageTime->setEnabled(kind == AirMediaKind::Image);
	};
	followKind();
	connect(part.kind, &QComboBox::currentIndexChanged, this, followKind);
	connect(part.browse, &QPushButton::clicked, this, [this, &part] {
		// Qt cannot let an exception through its event loop; the box simply does not open.
		try {
			browse(part);
		} catch (...) {
		}
	});

	auto *file = new QHBoxLayout;
	file->addWidget(part.path, 1);
	file->addWidget(part.browse);
	auto *animation = new QHBoxLayout;
	animation->addWidget(part.transition, 1);
	animation->addWidget(part.duration);
	// addRow gives a label its buddy only when the row is a single widget.
	auto *fileLabel = new QLabel(text("AirSettings.File"), box);
	fileLabel->setBuddy(part.path);
	auto *transitionLabel = new QLabel(text("AirSettings.Transition"), box);
	transitionLabel->setBuddy(part.transition);
	auto *form = new QFormLayout(box);
	form->addRow(kindLabel, part.kind);
	form->addRow(fileLabel, file);
	form->addRow(text("AirSettings.ImageTime"), part.imageTime);
	form->addRow(transitionLabel, animation);
	return box;
}

QGroupBox *AirSettingsDialog::addReplayAudio(const ReplayAudioOptions &audio, const TextLookup &text)
{
	auto *box = new QGroupBox(text("AirSettings.ReplayAudio"), this);
	audioSource_ = new WideList(box);
	audioSource_->setObjectName("replayAudioSource");
	// Any input can be here, so one long name must not widen the dialog past the screen.
	audioSource_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
	audioSource_->setMinimumContentsLength(kAudioSourceWidth);
	audioSource_->addItem(text("AirSettings.None"), QString());
	for (const AudioSourceChoice &source : audio.sources) {
		const QString name = cutName(shownSourceName(source.name, text));
		audioSource_->addItem(source.missing ? text("AirSettings.MissingAudioSource").arg(name) : name,
				      QString::fromStdString(source.uuid));
	}
	audioSource_->setCurrentIndex(audioSource_->findData(QString::fromStdString(audio.current.uuid)));
	audioSource_->setEnabled(audio.supported);
	audioSources_ = audio.sources;
	currentAudio_ = audio.current;
	currentAudioIndex_ = audioSource_->currentIndex();
	// The closed list cuts a longer name, and with it the mark of a missing source.
	const auto followSource = [this] {
		const QString shown = audioSource_->currentText();
		audioSource_->setToolTip(toolTipOf(shown));
		// Or a screen reader gets the tooltip, with its markup.
		audioSource_->setAccessibleDescription(shown);
	};
	followSource();
	connect(audioSource_, &QComboBox::currentIndexChanged, this, followSource);

	audioMode_ = new QComboBox(box);
	audioMode_->setObjectName("replayAudioMode");
	audioMode_->addItem(text("AirSettings.MuteProgram"), static_cast<int>(AirAudioMode::MuteProgram));
	audioMode_->addItem(text("AirSettings.PlayOver"), static_cast<int>(AirAudioMode::PlayOver));
	audioMode_->setCurrentIndex(audioMode_->findData(static_cast<int>(audio.mode)));
	audioMode_->setEnabled(audio.supported);
	auto *note = new QLabel(text("AirSettings.PlayOverNote"), box);
	note->setObjectName("replayAudioModeNote");
	note->setTextFormat(Qt::PlainText);
	note->setWordWrap(true);
	audioMode_->setAccessibleDescription(note->text());

	auto *form = new QFormLayout(box);
	form->addRow(text("AirSettings.ReplayAudioFrom"), audioSource_);
	form->addRow(text("AirSettings.WithAudio"), audioMode_);
	form->addRow(QString(), note);
	if (!audio.supported) {
		auto *reason = new QLabel(text("AirSettings.NoReplayAudio"), box);
		reason->setObjectName("replayAudioReason");
		form->addRow(reason);
	}
	return box;
}

void AirSettingsDialog::browse(const Part &part)
{
	// Not run with exec(): its nested event loop could outlive this dialog. As a child,
	// the box goes with it.
	auto *files = new QFileDialog(this);
	files->setObjectName("airFile");
	files->setAttribute(Qt::WA_DeleteOnClose);
	files->setFileMode(QFileDialog::ExistingFile);
	const bool image = static_cast<AirMediaKind>(part.kind->currentData().toInt()) == AirMediaKind::Image;
	files->setNameFilters(image ? imageFilters_ : videoFilters_);
	if (!part.path->text().isEmpty()) {
		const QFileInfo file(part.path->text());
		files->setDirectory(file.absolutePath());
		files->selectFile(file.fileName());
	}
	connect(files, &QFileDialog::fileSelected, part.path, &QLineEdit::setText);
	files->open();
}

AirMedia AirSettingsDialog::mediaOf(const Part &part)
{
	AirMedia media;
	media.kind = static_cast<AirMediaKind>(part.kind->currentData().toInt());
	media.path = part.path->text().toStdString();
	const std::chrono::milliseconds shown(std::lround(part.imageTime->value() * 1000));
	media.imageTime = shown == part.shownImageTime ? part.savedImageTime : shown;
	return media;
}

AirTransition AirSettingsDialog::transitionOf(const Part &part)
{
	AirTransition transition;
	transition.name = part.transition->currentData().toString().toStdString();
	transition.duration = std::chrono::milliseconds(part.duration->value());
	return transition;
}

AirSettings AirSettingsDialog::chosen() const
{
	AirSettings settings;
	settings.intro = mediaOf(intro_);
	settings.into = transitionOf(intro_);
	settings.outro = mediaOf(outro_);
	settings.back = transitionOf(outro_);
	return settings;
}

ReplayAudioSource AirSettingsDialog::chosenAudio() const
{
	const int index = audioSource_->currentIndex();
	if (index == currentAudioIndex_) {
		return currentAudio_;
	}
	if (index <= 0) {
		return {};
	}
	// The text of an entry is not always the name of its source.
	const AudioSourceChoice &source = audioSources_[static_cast<size_t>(index) - 1];
	return {source.uuid, source.name};
}

AirAudioMode AirSettingsDialog::chosenAudioMode() const
{
	return static_cast<AirAudioMode>(audioMode_->currentData().toInt());
}

} // namespace tapeloop::ui
