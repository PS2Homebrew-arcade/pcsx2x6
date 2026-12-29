// SPDX-FileCopyrightText: 2026 PCSX2x6 contributors
// SPDX-License-Identifier: GPL-3.0+

#include "CardReaderSettingsWidget.h"
#include "CardEditDialog.h"
#include "QtHost.h"
#include "QtUtils.h"
#include "SettingWidgetBinder.h"
#include "SettingsWindow.h"

#include "pcsx2/DEV9/ACCardFile.h"
#include "pcsx2/DEV9/ACCardReader.h"
#include "pcsx2/Host.h"

#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/HTTPDownloader.h"
#include "common/Path.h"

#include "fmt/format.h"

#include <algorithm>

#include <QtCore/QFileInfo>
#include <QtCore/QFileSystemWatcher>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QLocale>
#include <QtCore/QSignalBlocker>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtGui/QImage>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtGui/QPixmap>
#include <QtGui/QTransform>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QToolButton>
#include <QtWidgets/QTreeWidget>

static QString regionName(int region)
{
	switch (region)
	{
		case 0: return CardReaderSettingsWidget::tr("Japan (TE51, TED1)");
		case 1: return CardReaderSettingsWidget::tr("Export 1 (TE52, TED2)");
		case 2: return CardReaderSettingsWidget::tr("Export 2 (TE53)");
		default: return CardReaderSettingsWidget::tr("Unknown region");
	}
}

static QIcon dimmableIcon(const QPixmap& pm)
{
	QIcon icon(pm);
	QPixmap dim(pm.size());
	dim.setDevicePixelRatio(pm.devicePixelRatio());
	dim.fill(Qt::transparent);
	QPainter p(&dim);
	p.setOpacity(0.3);
	p.drawPixmap(0, 0, pm);
	p.end();
	icon.addPixmap(dim, QIcon::Disabled);
	return icon;
}

CardReaderSettingsWidget::CardReaderSettingsWidget(SettingsWindow* settings_dialog, QWidget* parent)
	: SettingsWidget(settings_dialog, parent)
{
	SettingsInterface* sif = dialog()->getSettingsInterface();

	setupTab(m_config, tr("Config"));
	m_reader_tab = setupTab(m_reader);

	//////////////////////////////////////////////////////////////////////////
	// Card Reader
	//////////////////////////////////////////////////////////////////////////
	for (const ACCardReader::ReaderInfo& r : ACCardReader::GetKnownReaders())
		m_config.game->addItem(QStringLiteral("%1 (%2)").arg(QString::fromUtf8(r.title)).arg(QString::fromUtf8(r.serial)), QString::fromUtf8(r.serial));

	// Per-game properties are about that game; otherwise follow the running one.
	const QString serial = QString::fromStdString(dialog()->isPerGameSettings() ? dialog()->getSerial() : ACCardReader::GetStatus().serial);
	if (const int idx = m_config.game->findData(serial); idx >= 0)
		m_config.game->setCurrentIndex(idx);
	m_config.game->setEnabled(!dialog()->isPerGameSettings());

	//////////////////////////////////////////////////////////////////////////
	// Connection
	//////////////////////////////////////////////////////////////////////////
	SettingWidgetBinder::BindWidgetToEnumSetting(sif, m_config.backend, "CardReader", "Backend",
		Pcsx2Config::ArcadeOptions::CardReaderBackendNames, ArcadeCardBackend::Native);
	SettingWidgetBinder::BindWidgetToStringSetting(sif, m_config.pipe, "CardReader", "Pipe");
	SettingWidgetBinder::BindWidgetToStringSetting(sif, m_config.api, "CardReader", "ApiUrl");

	dialog()->registerWidgetHelp(m_config.backend, tr("Backend"), tr("Built-in Reader (Native)"),
		tr("Built-in Reader emulates the card reader inside PCSX2x6; cards are files in the card folder. "
		   "External Reader passes the reader's serial line, byte for byte, through a pipe to any program that "
		   "emulates the reader, and cards are handled by that program. Games without a built-in reader always "
		   "use an external reader."));
	dialog()->registerWidgetHelp(m_config.pipe, tr("Pipe"), tr("Empty"),
		tr("Name or full path of the pipe the external reader serves. Empty uses the reader's default."));
	dialog()->registerWidgetHelp(m_config.api, tr("Reader API"), QStringLiteral("http://localhost:8080"),
		tr("Address of the external reader's web API, used to show its status and the inserted card's print here."));

	// Both inputs columns line up: the forms share one label width.
	const std::initializer_list<QLabel*> labels = {m_config.gameLabel, m_config.modelLabel, m_config.mediaLabel,
		m_config.readersLabel, m_config.backendLabel, m_config.pipeLabel, m_config.apiLabel};
	int label_width = 0;
	for (QLabel* label : labels)
		label_width = std::max(label_width, label->sizeHint().width());
	for (QLabel* label : labels)
		label->setMinimumWidth(label_width);

	//////////////////////////////////////////////////////////////////////////
	// Card Reader Slots: like the Memory Card Slots
	//////////////////////////////////////////////////////////////////////////
	m_slot_root[0] = m_reader.slot1;
	m_slot_root[1] = m_reader.slot2;
	m_slot_label[0] = m_reader.slot1Label;
	m_slot_label[1] = m_reader.slot2Label;
	m_slot_card[0] = m_reader.slot1Card;
	m_slot_card[1] = m_reader.slot2Card;
	m_insert[0] = m_reader.slot1Insert;
	m_insert[1] = m_reader.slot2Insert;
	m_eject[0] = m_reader.slot1Eject;
	m_eject[1] = m_reader.slot2Eject;
	m_select[0] = m_reader.select1;
	m_select[1] = m_reader.select2;
	const QPixmap eject_icon = QIcon::fromTheme(QStringLiteral("eject-line")).pixmap(64);
	for (u32 slot = 0; slot < 2; slot++)
	{
		m_slot_label[slot]->setFixedHeight(m_slot_label[slot]->fontMetrics().lineSpacing() * 2);
		m_insert[slot]->setIcon(dimmableIcon(eject_icon));
		m_eject[slot]->setIcon(dimmableIcon(eject_icon.transformed(QTransform().rotate(180))));
		connect(m_insert[slot], &QToolButton::clicked, this, [this, slot]() { insertPreselected(slot); });
		connect(m_eject[slot], &QToolButton::clicked, this, [this, slot]() { eject(slot); });
		connect(m_select[slot], &QPushButton::clicked, this, [this, slot]() { selectForReader(slot); });
		m_slot_card[slot]->setContextMenuPolicy(Qt::CustomContextMenu);
		connect(m_slot_card[slot], &QListWidget::customContextMenuRequested, this, [this, slot](const QPoint& pos) { slotMenu(slot, pos); });
	}

	//////////////////////////////////////////////////////////////////////////
	// Cards
	//////////////////////////////////////////////////////////////////////////
	SettingWidgetBinder::BindWidgetToFolderSetting(sif, m_reader.folder, m_reader.folderBrowse, m_reader.folderOpen,
		m_reader.folderReset, "CardReader", "Folder", Path::Combine(EmuFolders::DataRoot, "cards"));
	dialog()->registerWidgetHelp(m_reader.folder, tr("Card Folder"), tr("cards"),
		tr("Card images are kept in a sub-folder per game (named after its serial) under this folder."));

	m_reader.cards->header()->setSectionResizeMode(0, QHeaderView::Stretch);
	m_reader.cards->header()->setStretchLastSection(false);
	m_reader.cards->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
	m_reader.cards->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);

	SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_reader.keepOriginal, "CardReader", "KeepOriginalBin", false);
	dialog()->registerWidgetHelp(m_reader.keepOriginal, tr("Keep Original .bin"), tr("Unchecked"),
		tr("Older cards (.bin) are converted to the .card.png format the first time the game writes them. Their files "
		   "always go to the backups folder, which keeps the last 5 versions of each file. With this on, the original "
		   ".bin is also kept there under its own name, outside that rotation and never overwritten, so the card can "
		   "always be taken back to the old format."));

	connect(m_config.game, &QComboBox::currentIndexChanged, this, [this]() { updateReaderInfo(); refreshCards(); });
	connect(m_config.backend, &QComboBox::currentIndexChanged, this, &CardReaderSettingsWidget::updateReaderInfo);
	connect(m_config.pipe, &QLineEdit::textChanged, this, &CardReaderSettingsWidget::updateReaderInfo);
	connect(m_config.api, &QLineEdit::textChanged, this, [this]() { m_api_status.clear(); });
	connect(m_reader.folder, &QLineEdit::editingFinished, this, &CardReaderSettingsWidget::refreshCards);
	connect(m_reader.folderBrowse, &QPushButton::clicked, this, &CardReaderSettingsWidget::refreshCards);
	connect(m_reader.folderReset, &QPushButton::clicked, this, &CardReaderSettingsWidget::refreshCards);
	connect(m_reader.refresh, &QPushButton::clicked, this, &CardReaderSettingsWidget::refreshCards);
	connect(m_reader.create, &QPushButton::clicked, this, &CardReaderSettingsWidget::onNewCard);
	connect(m_reader.rename, &QPushButton::clicked, this, &CardReaderSettingsWidget::renameSelected);
	connect(m_reader.edit, &QPushButton::clicked, this, &CardReaderSettingsWidget::editSelected);
	connect(m_reader.remove, &QPushButton::clicked, this, &CardReaderSettingsWidget::deleteSelected);
	connect(m_reader.cards, &QTreeWidget::customContextMenuRequested, this, &CardReaderSettingsWidget::cardMenu);
	connect(m_reader.cards, &QTreeWidget::itemSelectionChanged, this, &CardReaderSettingsWidget::updateStatus);

	m_watcher = new QFileSystemWatcher(this);
	m_refresh = new QTimer(this); // a save is a write and a rename: refresh once
	m_refresh->setSingleShot(true);
	m_refresh->setInterval(250);
	connect(m_refresh, &QTimer::timeout, this, &CardReaderSettingsWidget::refreshCards);
	connect(m_watcher, &QFileSystemWatcher::directoryChanged, m_refresh, qOverload<>(&QTimer::start));

	m_timer = new QTimer(this);
	connect(m_timer, &QTimer::timeout, this, &CardReaderSettingsWidget::updateStatus);
	m_timer->start(500);

	updateReaderInfo();
	refreshCards();
}

CardReaderSettingsWidget::~CardReaderSettingsWidget() = default;

std::string CardReaderSettingsWidget::selectedSerial() const
{
	return m_config.game->currentData().toString().toStdString();
}

std::string CardReaderSettingsWidget::cardDirectory() const
{
	const std::string serial = selectedSerial();
	const ACCardReader::Status st = ACCardReader::GetStatus();
	if (st.serial == serial && !st.card_dir.empty())
		return st.card_dir; // what the running reader actually uses
	return ACCardReader::GetCardDirectory(serial, dialog()->getEffectiveStringValue("CardReader", "Folder", ""));
}

void CardReaderSettingsWidget::updateReaderInfo()
{
	const std::string serial = selectedSerial();
	const ACCardReader::ReaderInfo* info = ACCardReader::GetReaderInfo(serial);
	if (!info)
		return;
	m_config.model->setText(info->shutter ? tr("%1, motorized shutter").arg(QString::fromUtf8(info->model)) : QString::fromUtf8(info->model));
	m_config.media->setText(QString::fromUtf8(ACCardReader::GetMediaName(info->media)));
	m_config.readers->setText(QString::number(info->readers));
	// The tab is named after the reader, without the description in brackets.
	const QString model = QString::fromUtf8(info->model);
	setTabTitle(m_reader_tab, model.left(model.indexOf(QStringLiteral(" (")))); // whole name when there is none
	m_config.pipe->setPlaceholderText(QString::fromUtf8(info->pipe));

	// Effective value, not the combo index: per-game combos start with "Use Global Setting".
	const std::string want = dialog()->getEffectiveStringValue("CardReader", "Backend", "Native");
	ACCardReader::Backend backend = ACCardReader::Backend::Native;
	for (u32 i = 0; Pcsx2Config::ArcadeOptions::CardReaderBackendNames[i]; i++)
	{
		if (want == Pcsx2Config::ArcadeOptions::CardReaderBackendNames[i])
			backend = static_cast<ACCardReader::Backend>(i);
	}
	backend = ACCardReader::GetEffectiveBackend(serial, backend);
	const QString path = QString::fromStdString(ACCardReader::GetPipePath(serial, dialog()->getEffectiveStringValue("CardReader", "Pipe", "")));
	m_config.pipeHint->setText(tr("The reader's serial line is served at %1. Start the external reader before the game.").arg(path));
	for (u32 slot = 0; slot < 2; slot++)
	{
		m_slot_root[slot]->setVisible(slot < info->readers);
		m_select[slot]->setVisible(slot < info->readers);
	}
	m_reader.slotsBox->setVisible(backend == ACCardReader::Backend::Native);
	m_reader.cardsBox->setVisible(backend == ACCardReader::Backend::Native);
	m_reader.extBox->setVisible(backend == ACCardReader::Backend::External);
	setTabVisible(m_reader_tab, backend != ACCardReader::Backend::Disabled);
	m_config.connectionForm->setRowVisible(m_config.pipeHint, backend == ACCardReader::Backend::External);
	m_config.connectionForm->setRowVisible(m_config.api, backend == ACCardReader::Backend::External);
	m_api_status.clear();
	m_reader.create->setEnabled(info->native && info->card_size != 0);
	m_reader.create->setVisible(!printedCards());
	m_reader.cardHint->setVisible(printedCards());
	for (QListWidget* box : m_slot_card)
	{
		const int row = printedCards() ? std::max(box->iconSize().height(), box->fontMetrics().height()) + 4 : box->fontMetrics().height() + 4;
		box->setFixedHeight((stackable() ? 2 : 1) * row + 2 * box->frameWidth() + 4);
	}
	updateStatus();
}

void CardReaderSettingsWidget::refreshCards()
{
	const QString keep = selectedCardName();
	m_reader.cards->clear();
	const std::string dir = cardDirectory();
	if (!m_watcher->directories().isEmpty())
		m_watcher->removePaths(m_watcher->directories());
	if (FileSystem::DirectoryExists(dir.c_str()))
		m_watcher->addPath(QString::fromStdString(dir));
	const ACCardReader::ReaderInfo* info = ACCardReader::GetReaderInfo(selectedSerial());
	const QString media = (info && info->media == ACCardReader::Media::Magnetic) ? tr("Magnetic") : tr("IC");
	for (const std::string& name : ACCardReader::ListCards(dir))
	{
		const std::string path = Path::Combine(dir, name);
		QTreeWidgetItem* item = new QTreeWidgetItem(m_reader.cards);
		item->setText(0, QString::fromStdString(name));
		QString type = ACCardFile::IsLegacyCardFile(name) ? tr("%1 (old .bin)").arg(media) : media;
		QString tip = ACCardFile::IsLegacyCardFile(name) ? tr("Saved as .card.png the next time the game writes it.") : QString();
		if (ACCardReader::HasCardRegions(selectedSerial()))
		{
			const int region = ACCardReader::GetCardRegion(path);
			type += QStringLiteral(", ") + regionName(region);
			tip = (region < 0 ? tr("Not a Tekken 5 card: the game will reject it.") :
			                    tr("Issued for %1: The game might reject it.").arg(regionName(region))) +
			      (tip.isEmpty() ? QString() : QLatin1Char('\n') + tip);
		}
		item->setText(1, type);
		item->setToolTip(1, tip);
		item->setText(2, QLocale::system().toString(QFileInfo(QString::fromStdString(path)).lastModified(), QLocale::ShortFormat));
		if (printedCards())
			item->setIcon(0, QPixmap::fromImage(renderCard(cardFace(path)).scaled(m_reader.cards->iconSize(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
		if (item->text(0) == keep)
			m_reader.cards->setCurrentItem(item);
	}
	m_slot_shown[0].clear(); // the slots show the cards again too
	m_slot_shown[1].clear();
	updateStatus();
}

void CardReaderSettingsWidget::updateStatus()
{
	const std::string serial = selectedSerial();
	const ACCardReader::Status st = ACCardReader::GetStatus();
	const bool running = QtHost::IsVMValid() && st.serial == serial;
	const bool native = running && st.backend == ACCardReader::Backend::Native;
	if (!m_reader.extBox->isHidden())
	{
		QString text = tr("Not running.");
		if (running)
		{
			text = st.pipe_connected ? tr("Game connected to the external reader at %1.").arg(QString::fromStdString(st.pipe_path)) :
			                           tr("Game waiting for an external reader at %1...").arg(QString::fromStdString(st.pipe_path));
		}
		m_reader.extStatus->setText(text + QStringLiteral("\n\n") + m_api_text);
		if (isVisible())
			pollApi();
		return;
	}

	// A card just came out of the reader (maybe a new one from the dispenser): show it.
	if (running && st.prints != m_prints)
	{
		m_prints = st.prints;
		refreshCards();
		const QList<QTreeWidgetItem*> found = m_reader.cards->findItems(QString::fromStdString(std::string(Path::GetFileName(st.last_card))), Qt::MatchExactly, 0);
		if (!found.isEmpty())
			m_reader.cards->setCurrentItem(found.first());
		m_preview_path.clear(); // redraw even if the same card stays selected
	}
	updatePreview();

	m_reader.status->setText(!running                                      ? tr("Not running. Cards can be inserted while the game runs with the built-in reader.") :
							 st.backend == ACCardReader::Backend::Disabled ? tr("Running: card reader disabled.") :
																			 tr("Running: built-in reader."));

	const std::string dir = cardDirectory();
	const std::string name = selectedCardName().toStdString();
	for (u32 slot = 0; slot < 2; slot++)
	{
		std::vector<std::string> pre;
		for (u32 i = 0; i < (stackable() ? ACCardReader::MAX_STACKED : 1); i++)
		{
			const std::string path = ACCardReader::GetPreselectedCard(slot, i);
			if (!path.empty() && Path::GetDirectory(path) == dir && (i == 0 || !pre.empty()))
				pre.push_back(path);
		}
		const bool here = !pre.empty();
		QString inserted = running ? QString::fromStdString(st.cards[slot]) : QString();
		const bool two = running && !st.stacked[slot].empty();
		if (two)
			inserted += QLatin1Char('\n') + QString::fromStdString(st.stacked[slot]);
		// Two short lines: what is on the reader, then what the game did with it (the names are in the tooltip).
		QString label = inserted.isEmpty() ? tr("Reader %1: Empty").arg(slot + 1) :
		                two                ? tr("Reader %1: 2 Cards are Inserted").arg(slot + 1) :
		                                     tr("Reader %1: Card is Inserted").arg(slot + 1);
		if (!inserted.isEmpty())
		{
			if (!st.can_eject[slot])
				label += tr(" (locked)");
			const auto when = [](std::time_t t) { return QLocale::system().toString(QDateTime::fromSecsSinceEpoch(t).time(), QLocale::ShortFormat); };
			label += QLatin1Char('\n') + (!st.last_read[slot] ? tr("Not read yet") : tr("Read %1").arg(when(st.last_read[slot])));
			if (st.last_write[slot])
				label += tr(", written %1").arg(when(st.last_write[slot]));
		}
		m_slot_label[slot]->setText(label);
		m_slot_label[slot]->setToolTip(inserted.isEmpty()  ? QString() :
									   !st.can_eject[slot] ? tr("%1\nLocked: the game is using the card.").arg(inserted) :
															 inserted);
		QString shown;
		for (const std::string& path : pre)
			shown += QString::fromStdString(path) + QFileInfo(QString::fromStdString(path)).lastModified().toString();
		if (shown != m_slot_shown[slot])
		{
			m_slot_shown[slot] = shown;
			m_slot_card[slot]->clear();
			for (const std::string& path : pre)
			{
				QListWidgetItem* item = new QListWidgetItem(QString::fromUtf8(Path::GetFileName(path)), m_slot_card[slot]);
				item->setToolTip(item->text());
				if (!FileSystem::FileExists(path.c_str()))
					item->setText(tr("%1 [Missing]").arg(item->text()));
				else if (printedCards())
					item->setIcon(QPixmap::fromImage(renderCard(cardFace(path)).scaled(m_slot_card[slot]->iconSize(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
			}
		}
		m_insert[slot]->setEnabled(native && here && st.can_insert[slot]);
		m_eject[slot]->setEnabled(native && !st.cards[slot].empty() && st.can_eject[slot]);
		m_select[slot]->setEnabled(!name.empty());
	}
	// A card on a reader stays put until it comes out.
	const bool in_reader = running && (std::find(std::begin(st.cards), std::end(st.cards), name) != std::end(st.cards) ||
	                                   std::find(std::begin(st.stacked), std::end(st.stacked), name) != std::end(st.stacked));
	m_reader.rename->setEnabled(!name.empty() && !in_reader);
	m_reader.edit->setEnabled(!name.empty() && !in_reader);
	m_reader.remove->setEnabled(!name.empty() && !in_reader);
}

QString CardReaderSettingsWidget::selectedCardName() const
{
	const QList<QTreeWidgetItem*> selected = m_reader.cards->selectedItems();
	return selected.isEmpty() ? QString() : selected.first()->text(0);
}

void CardReaderSettingsWidget::renameSelected()
{
	const QString name = selectedCardName();
	if (name.isEmpty())
		return;
	const QString new_name = QInputDialog::getText(QtUtils::GetRootWidget(this), tr("Rename Card"), tr("New card name:"),
		QLineEdit::Normal, name);
	if (new_name.isEmpty() || new_name == name)
		return;
	Error error;
	if (!ACCardReader::RenameCard(cardDirectory(), name.toStdString(), new_name.toStdString(), &error))
	{
		QMessageBox::critical(QtUtils::GetRootWidget(this), tr("Rename Card"),
			tr("Could not rename the card: %1").arg(QString::fromStdString(error.GetDescription())));
		return;
	}
	refreshCards(); // the pre-selection followed the card
}

void CardReaderSettingsWidget::editSelected()
{
	const QString name = selectedCardName();
	if (name.isEmpty())
		return;
	CardEditDialog dlg(QtUtils::GetRootWidget(this), selectedSerial(), cardDirectory(), name.toStdString());
	dlg.exec();
	m_preview_path.clear(); // the art may have changed
	refreshCards();
}

void CardReaderSettingsWidget::deleteSelected()
{
	const QString name = selectedCardName();
	if (name.isEmpty())
		return;
	if (QMessageBox::question(QtUtils::GetRootWidget(this), tr("Delete Card"),
			tr("Are you sure you wish to delete the card '%1'?\n\n"
			   "A copy of its files is kept in the backups folder.")
				.arg(name)) != QMessageBox::Yes)
		return;
	Error error;
	if (!ACCardReader::DeleteCard(cardDirectory(), name.toStdString(), &error))
	{
		QMessageBox::critical(QtUtils::GetRootWidget(this), tr("Delete Card"),
			tr("Could not delete the card: %1").arg(QString::fromStdString(error.GetDescription())));
		return;
	}
	refreshCards();
}

void CardReaderSettingsWidget::cardMenu(const QPoint& pos)
{
	QMenu menu(this);
	const ACCardReader::ReaderInfo* info = ACCardReader::GetReaderInfo(selectedSerial());
	if (!selectedCardName().isEmpty())
	{
		for (u32 slot = 0; info && slot < info->readers; slot++)
			connect(menu.addAction(m_select[slot]->text()), &QAction::triggered, this, [this, slot]() { selectForReader(slot); });
		for (u32 slot = 0; stackable() && slot < info->readers; slot++)
		{
			QAction* second = menu.addAction(tr("Select as Second Card in Reader %1").arg(slot + 1));
			second->setEnabled(m_slot_card[slot]->count() > 0);
			connect(second, &QAction::triggered, this, [this, slot]() { selectForReader(slot, 1); });
		}
		menu.addSeparator();
		menu.addAction(tr("Rename"), this, &CardReaderSettingsWidget::renameSelected)->setEnabled(m_reader.rename->isEnabled());
		menu.addAction(tr("Edit..."), this, &CardReaderSettingsWidget::editSelected)->setEnabled(m_reader.edit->isEnabled());
		menu.addAction(tr("Delete"), this, &CardReaderSettingsWidget::deleteSelected)->setEnabled(m_reader.remove->isEnabled());
		menu.addSeparator();
	}
	if (m_reader.create->isVisible())
		connect(menu.addAction(tr("Create")), &QAction::triggered, this, &CardReaderSettingsWidget::onNewCard);
	connect(menu.addAction(tr("Open Card Folder")), &QAction::triggered, this,
		[this]() { QtUtils::OpenURL(this, QUrl::fromLocalFile(QString::fromStdString(cardDirectory()))); });
	menu.exec(m_reader.cards->viewport()->mapToGlobal(pos));
}

void CardReaderSettingsWidget::onNewCard()
{
	const std::string serial = selectedSerial();
	const QString default_name = QStringLiteral("card%1").arg(m_reader.cards->topLevelItemCount() + 1);
	QString name;
	int region = 0;
	if (!ACCardReader::HasCardRegions(serial))
	{
		name = QInputDialog::getText(this, tr("New Card"), tr("Card name:"), QLineEdit::Normal, default_name);
	}
	else
	{
		QDialog dlg(this);
		dlg.setWindowTitle(tr("New Card"));
		QFormLayout* form = new QFormLayout(&dlg);
		QLineEdit* edit = new QLineEdit(default_name, &dlg);
		QComboBox* combo = new QComboBox(&dlg);
		for (int r = 0; r < 3; r++)
			combo->addItem(regionName(r));
		combo->setPlaceholderText(tr("Select the card's region"));
		combo->setCurrentIndex(-1);
		form->addRow(tr("Card name:"), edit);
		form->addRow(tr("Region:"), combo);
		QLabel* hint = new QLabel(tr("The card only works with games of this region; it can't be changed later."), &dlg);
		hint->setWordWrap(true);
		form->addRow(hint);
		QDialogButtonBox* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
		QPushButton* ok = buttons->button(QDialogButtonBox::Ok);
		const auto validate = [&]() { ok->setEnabled(combo->currentIndex() >= 0 && !edit->text().isEmpty()); };
		validate();
		connect(combo, &QComboBox::currentIndexChanged, &dlg, validate);
		connect(edit, &QLineEdit::textChanged, &dlg, validate);
		connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
		connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
		form->addRow(buttons);
		if (dlg.exec() == QDialog::Accepted)
		{
			name = edit->text();
			region = combo->currentIndex();
		}
	}
	if (name.isEmpty())
		return;
	const std::string path = ACCardReader::CreateCard(serial, cardDirectory(), name.toStdString(), static_cast<u8>(region));
	if (path.empty())
	{
		QMessageBox::critical(this, tr("New Card"), tr("Could not create the card. Does a card with that name already exist?"));
		return;
	}
	refreshCards();
	const QList<QTreeWidgetItem*> found = m_reader.cards->findItems(QString::fromStdString(std::string(Path::GetFileName(path))), Qt::MatchExactly, 0);
	if (!found.isEmpty())
		m_reader.cards->setCurrentItem(found.first());
}

// The selected card becomes the reader's pre-selected card (index 0), or the second card stacked on it
// (index 1): what its Insert button and hotkey put on it.
void CardReaderSettingsWidget::selectForReader(u32 slot, u32 index)
{
	const QString name = selectedCardName();
	if (name.isEmpty())
		return;
	ACCardReader::SetPreselectedCard(slot, Path::Combine(cardDirectory(), name.toStdString()), index);
	updateStatus();
}

void CardReaderSettingsWidget::slotMenu(u32 slot, const QPoint& pos)
{
	if (!stackable() || m_slot_card[slot]->count() < 2)
		return;
	QMenu menu(this);
	connect(menu.addAction(tr("Clear Second Card")), &QAction::triggered, this, [this, slot]() {
		ACCardReader::SetPreselectedCard(slot, {}, 1);
		updateStatus();
	});
	menu.exec(m_slot_card[slot]->viewport()->mapToGlobal(pos));
}

void CardReaderSettingsWidget::insertPreselected(u32 slot)
{
	std::vector<std::string> paths = ACCardReader::GetPreselectedCards(slot);
	if (paths.empty() || Path::GetDirectory(paths[0]) != cardDirectory())
		return;
	if (paths.size() > 1 && (!stackable() || Path::GetDirectory(paths[1]) != cardDirectory()))
		paths.pop_back();
	Host::RunOnCPUThread([slot, paths]() {
		if (!ACCardReader::InsertCard(slot, paths))
			Host::ReportErrorAsync("Card Reader", fmt::format("Could not insert {} (see the log).", Path::GetFileName(paths[0])));
	});
}

void CardReaderSettingsWidget::eject(u32 slot)
{
	Host::RunOnCPUThread([slot]() { ACCardReader::EjectCard(slot); });
}

bool CardReaderSettingsWidget::printedCards() const
{
	const ACCardReader::ReaderInfo* info = ACCardReader::GetReaderInfo(selectedSerial());
	return info && info->media == ACCardReader::Media::Magnetic;
}

bool CardReaderSettingsWidget::stackable() const
{
	const ACCardReader::ReaderInfo* info = ACCardReader::GetReaderInfo(selectedSerial());
	return info && info->media == ACCardReader::Media::IC;
}

// The card's front as a card: rounded corners and an edge around the face.
QImage CardReaderSettingsWidget::renderCard(const QImage& face)
{
	const QRectF rect(1, 1, ACCardFile::PANEL_W - 2, ACCardFile::PANEL_H - 2);
	QImage card(ACCardFile::PANEL_W, ACCardFile::PANEL_H, QImage::Format_ARGB32_Premultiplied);
	card.fill(Qt::transparent);
	QPainter p(&card);
	p.setRenderHint(QPainter::Antialiasing);
	QPainterPath shape;
	shape.addRoundedRect(rect, 21, 21);
	p.fillPath(shape, Qt::white);
	p.setClipPath(shape);
	if (!face.isNull())
		p.drawImage(QPoint(0, 0), face);
	p.setClipping(false);
	p.setPen(QPen(QColor(0xb0, 0xb0, 0xb0), 2));
	p.drawPath(shape);
	return card;
}

// A card file's front: art and print, as the file's visible image shows it.
QImage CardReaderSettingsWidget::cardFace(const std::string& path)
{
	ACCardFile::Card card;
	if (!ACCardFile::Load(path, &card, nullptr))
		return {};
	const RGBA8Image face = ACCardFile::RenderFront(card);
	return QImage(reinterpret_cast<const uchar*>(face.GetPixels()), face.GetWidth(), face.GetHeight(), QImage::Format_RGBA8888).copy();
}

// Bare ink (what an external reader reports) on a plain front.
QImage CardReaderSettingsWidget::inkFace(const QImage& ink)
{
	QImage face(ACCardFile::PANEL_W, ACCardFile::PANEL_H, QImage::Format_ARGB32_Premultiplied);
	face.fill(Qt::white);
	QPainter p(&face);
	if (!ink.isNull())
		p.drawImage(QPoint(ACCardFile::PRINT_X, ACCardFile::PRINT_Y), ink);
	return face;
}

void CardReaderSettingsWidget::updatePreview()
{
	m_reader.preview->setVisible(printedCards());
	if (!printedCards())
		return;
	const QList<QTreeWidgetItem*> selected = m_reader.cards->selectedItems();
	const QString path = selected.isEmpty() ?
	                         QString() :
	                         QString::fromStdString(Path::Combine(cardDirectory(), selected.first()->text(0).toStdString()));
	const QDateTime time = path.isEmpty() ? QDateTime() : QFileInfo(path).lastModified();
	if (path == m_preview_path && time == m_preview_time)
		return;
	m_preview_path = path;
	m_preview_time = time;
	if (path.isEmpty())
	{
		m_reader.preview->clear();
		return;
	}
	m_reader.preview->setPixmap(QPixmap::fromImage(renderCard(cardFace(path.toStdString())).scaled(m_reader.preview->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
}

// The external reader's state, from its web API: /api/v1/status every tick, and the card
// list (with each print as a data: URL) only when the status changes, so finished prints
// show up after the card is ejected.
// One API serves one reader; two-reader cabinets would need an address per reader.
void CardReaderSettingsWidget::pollApi()
{
	if (!m_http)
	{
		m_http = HTTPDownloader::Create();
		m_http->SetTimeout(3.0f); // a local server answers at once; don't wait 30 s to say it isn't there
	}
	if (m_http->HasAnyRequests())
	{
		m_http->PollRequests();
		return;
	}

	QString base = QString::fromStdString(dialog()->getEffectiveStringValue("CardReader", "ApiUrl", ""));
	if (base.isEmpty())
		base = m_config.api->placeholderText();
	while (base.endsWith(QLatin1Char('/')))
		base.chop(1);

	m_http->CreateRequest((base + QStringLiteral("/api/v1/status")).toStdString(),
		[this, base](s32 code, const std::string&, HTTPDownloader::Request::Data data) {
			if (code != HTTPDownloader::HTTP_STATUS_OK)
			{
				m_api_text = tr("No reader API at %1.").arg(base);
				m_api_status.clear();
				m_reader.extPreview->clear();
				return;
			}
			const QByteArray body(reinterpret_cast<const char*>(data.data()), static_cast<qsizetype>(data.size()));
			if (body == m_api_status)
				return;
			m_api_status = body;

			const QJsonObject st = QJsonDocument::fromJson(body).object();
			const QString card = st[QStringLiteral("cardname")].toString();
			QString reader;
			if (st[QStringLiteral("hasCard")].toBool())
				reader = tr("card %1 in the reader").arg(card);
			else if (st[QStringLiteral("inserted")].toBool())
				reader = tr("card %1 at the slot").arg(card);
			else if (st[QStringLiteral("waitingForCard")].toBool())
				reader = tr("waiting for a card");
			else
				reader = tr("empty");
			m_api_text = tr("Reader: %1\nDispenser: %2").arg(reader).arg(st[QStringLiteral("dispenser")].toString() == QStringLiteral("empty") ? tr("empty") : tr("full"));
			if (card.isEmpty())
			{
				m_reader.extPreview->clear();
				return;
			}

			m_http->CreateRequest((base + QStringLiteral("/api/v1/cards")).toStdString(),
				[this, card](s32 code, const std::string&, HTTPDownloader::Request::Data data) {
					if (code != HTTPDownloader::HTTP_STATUS_OK)
						return;
					const QJsonArray cards = QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char*>(data.data()),
																		 static_cast<qsizetype>(data.size())))
			                                     .array();
					for (const QJsonValue& v : cards)
					{
						const QJsonObject c = v.toObject();
						if (!c[QStringLiteral("active")].toBool() && c[QStringLiteral("relative")].toString() != card)
							continue;
						// "data:image/png;base64, <png>"; empty when nothing is printed yet.
						const QString url = c[QStringLiteral("image")].toString();
						const QImage print = QImage::fromData(QByteArray::fromBase64(url.mid(url.indexOf(QLatin1Char(',')) + 1).trimmed().toLatin1()));
						m_reader.extPreview->setPixmap(QPixmap::fromImage(renderCard(inkFace(print)).scaled(m_reader.extPreview->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
						return;
					}
				});
		});
}

#include "moc_CardReaderSettingsWidget.cpp"
