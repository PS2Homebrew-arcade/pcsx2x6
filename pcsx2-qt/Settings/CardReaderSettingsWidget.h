// SPDX-FileCopyrightText: 2026 PCSX2x6 contributors
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "ui_CardReaderCardsTab.h"
#include "ui_CardReaderConfigTab.h"

#include "SettingsWidget.h"

#include <QtCore/QDateTime>

#include <memory>
#include <string>

class HTTPDownloader;

class QFileSystemWatcher;
class QImage;
class QTimer;

// Arcade card readers: which reader the game has, where its UART goes (native
// emulation or an external reader over a pipe) and, for native readers, the card files.
class CardReaderSettingsWidget : public SettingsWidget
{
	Q_OBJECT

public:
	CardReaderSettingsWidget(SettingsWindow* dialog, QWidget* parent);
	~CardReaderSettingsWidget();

	static QImage renderCard(const QImage& face);

private:
	std::string selectedSerial() const;
	std::string cardDirectory() const;
	void updateReaderInfo();
	void updateStatus();
	void refreshCards();
	void onNewCard();
	QString selectedCardName() const;
	void renameSelected();
	void deleteSelected();
	void cardMenu(const QPoint& pos);
	void selectForReader(u32 slot, u32 index = 0);
	void insertPreselected(u32 slot);
	void eject(u32 slot);
	bool printedCards() const;
	bool stackable() const; // the reader takes a second card stacked on the first (IC)
	void slotMenu(u32 slot, const QPoint& pos);
	void updatePreview();
	void pollApi();
	void editSelected();
	static QImage cardFace(const std::string& path);
	static QImage inkFace(const QImage& ink);

	Ui::CardReaderConfigTab m_config;
	Ui::CardReaderCardsTab m_reader;
	QWidget* m_reader_tab;
	std::unique_ptr<HTTPDownloader> m_http;
	QByteArray m_api_status; // last /status reply: the card list is fetched again when it changes
	QString m_api_text; // what the API last said about the reader
	QWidget* m_slot_root[2];
	QLabel* m_slot_label[2]; // what is on the reader
	QListWidget* m_slot_card[2]; // the reader's pre-selected cards
	QString m_slot_shown[2]; // pre-selected card (and its time) the slot shows
	QToolButton* m_insert[2];
	QToolButton* m_eject[2];
	QPushButton* m_select[2];
	QTimer* m_timer;
	QFileSystemWatcher* m_watcher; // the card folder
	QTimer* m_refresh; // refreshes the cards once a burst of folder changes settles
	QString m_preview_path; // card shown in the preview, and when it was last changed
	QDateTime m_preview_time;
	u32 m_prints = 0; // reader's print counter last seen
};
