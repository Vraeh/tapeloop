// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/BufferSettings.hpp"
#include "ui/DockText.hpp"

#include <QDialog>

class QCheckBox;
class QComboBox;
class QSpinBox;

namespace tapeloop::ui {

class SourceSettingsDialog : public QDialog {
public:
	SourceSettingsDialog(const QString &sourceName, const SourceSettings &current, const BufferSettings &global,
			     const TextLookup &text, QWidget *parent = nullptr);

	// The selection is not the dialog's and stays unset.
	SourceSettings chosen() const;

private:
	QCheckBox *ownLength_;
	QSpinBox *length_;
	QCheckBox *ownResolution_;
	QComboBox *resolution_;
	QCheckBox *ownActivation_;
	QCheckBox *activate_;
};

} // namespace tapeloop::ui
