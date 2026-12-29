// SPDX-FileCopyrightText: 2026 PCSX2x6 contributors
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "pcsx2/DEV9/ACCardFile.h"

#include <QtCore/QHash>
#include <QtGui/QImage>
#include <QtWidgets/QDialog>

#include <string>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QSlider;

class CardEditDialog : public QDialog
{
	Q_OBJECT

public:
	CardEditDialog(QWidget* parent, const std::string& serial = {}, const std::string& dir = {}, const std::string& card = {});
	~CardEditDialog();

private:
	struct Side
	{
		QComboBox* art;
		QComboBox* fit;
		QPushButton* browse;
	};

	std::string serial() const;
	std::string cardPath() const;
	bool printed() const;
	void fillCards(const std::string& select = {});
	void chooseImage(const Side& side);
	void loadCard();
	QString hexDump(const std::vector<u8>& data) const;
	void parseHex();
	QImage art(const Side& side, bool front) const;
	QImage source(const QString& path) const;
	void updatePreview();
	void save();

	std::string m_dir; // card folder given by the caller (Card Reader settings), else the setting's
	ACCardFile::Card m_card;
	bool m_loaded = false;
	std::vector<u8> m_data; // the card data as edited
	bool m_data_ok = true; // m_hex parses to a card-sized block
	QString m_notice; // about the card (read error, saved), shown when nothing more urgent is
	mutable QHash<QString, QImage> m_sources; // chosen images as loaded
	QString m_image_dir; // where the last image was picked

	QComboBox* m_game;
	QComboBox* m_cardList;
	QLabel* m_dataInfo;
	QPushButton* m_dataEdit;
	QWidget* m_dataBox;
	QPlainTextEdit* m_hex;
	QLabel* m_dataError;
	Side m_front;
	Side m_back;
	QLabel* m_veilLabel;
	QSlider* m_veil;
	QCheckBox* m_guides;
	QLabel* m_frontView;
	QLabel* m_backView;
	QLabel* m_status;
	QPushButton* m_save;
};
