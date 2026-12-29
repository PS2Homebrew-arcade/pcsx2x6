// SPDX-FileCopyrightText: 2026 PCSX2x6 contributors
// SPDX-License-Identifier: GPL-3.0+

#include "CardEditDialog.h"
#include "CardReaderSettingsWidget.h"

#include "pcsx2/DEV9/ACCardReader.h"
#include "pcsx2/Host.h"

#include "common/Error.h"
#include "common/Path.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QSignalBlocker>
#include <QtGui/QFontDatabase>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSlider>
#include <QtWidgets/QVBoxLayout>

#include <algorithm>
#include <cstring>

static constexpr int PRINT_W = 336; // the print head's window on the front (ACCardFile ink size)
static constexpr int PRINT_H = 576;
static constexpr int KEEP = 0; // art combo rows: current, blank, then the image the user chose
static constexpr int PLAIN = 1;

enum class Fit : int
{
	Fill, // cover the card, crop the overflow
	Fit, // whole image, white borders
	Stretch, // exactly the card, distorted
};

static QImage ToQImage(const RGBA8Image& img)
{
	if (!img.IsValid())
		return {};
	return QImage(reinterpret_cast<const uchar*>(img.GetPixels()), img.GetWidth(), img.GetHeight(), QImage::Format_RGBA8888).copy();
}

static RGBA8Image ToRGBA8(const QImage& image)
{
	if (image.isNull())
		return {};
	const QImage img = image.convertToFormat(QImage::Format_RGBA8888);
	RGBA8Image ret(img.width(), img.height());
	for (int y = 0; y < img.height(); y++)
		std::memcpy(ret.GetPixels() + y * img.width(), img.constScanLine(y), img.width() * sizeof(u32));
	return ret;
}

// An image as card art: upright (a landscape image is turned, the reader's IN edge on top), card-sized.
static QImage FitArt(QImage src, Fit fit)
{
	if (src.width() > src.height())
		src = src.transformed(QTransform().rotate(90));
	QImage out(ACCardFile::PANEL_W, ACCardFile::PANEL_H, QImage::Format_ARGB32);
	out.fill(Qt::white);
	QPainter p(&out);
	p.setRenderHint(QPainter::SmoothPixmapTransform);
	if (fit == Fit::Stretch)
	{
		p.drawImage(out.rect(), src);
		return out;
	}
	const qreal sx = qreal(out.width()) / src.width();
	const qreal sy = qreal(out.height()) / src.height();
	const qreal s = (fit == Fit::Fill) ? std::max(sx, sy) : std::min(sx, sy);
	const QSizeF size(src.width() * s, src.height() * s);
	p.drawImage(QRectF(QPointF((out.width() - size.width()) / 2, (out.height() - size.height()) / 2), size), src);
	return out;
}

// Whitens the plate under the print window (the window grown by the stock frame's 9 px margin)
static void Veil(QImage& art, qreal alpha)
{
	if (alpha <= 0)
		return;
	QPainter p(&art);
	p.setRenderHint(QPainter::Antialiasing);
	QPainterPath plate;
	plate.addRoundedRect(QRectF(ACCardFile::PRINT_X - 9, ACCardFile::PRINT_Y - 9, PRINT_W + 18, PRINT_H + 18), 16, 16);
	p.fillPath(plate, QColor(255, 255, 255, qRound(alpha * 255)));
}

CardEditDialog::CardEditDialog(QWidget* parent, const std::string& serial, const std::string& dir, const std::string& card)
	: QDialog(parent)
	, m_dir(dir)
{
	setWindowTitle(tr("Edit Card"));

	m_game = new QComboBox(this);
	for (const ACCardReader::ReaderInfo& r : ACCardReader::GetKnownReaders())
		m_game->addItem(QStringLiteral("%1 (%2)").arg(QString::fromUtf8(r.title)).arg(QString::fromUtf8(r.serial)), QString::fromUtf8(r.serial));
	if (const int idx = m_game->findData(QString::fromStdString(serial)); idx >= 0)
		m_game->setCurrentIndex(idx);
	m_cardList = new QComboBox(this);

	// Card data: a hex view of the bytes the reader hands the game, hidden until asked for.
	m_dataInfo = new QLabel(this);
	m_dataEdit = new QPushButton(tr("Edit Raw Data"), this);
	m_dataEdit->setCheckable(true);
	m_dataBox = new QWidget(this);
	QLabel* warning = new QLabel(tr("Advanced: Changing this data can make the card unreadable or erase progress in-game. A backup of the card will be created when you save."),
		m_dataBox);
	warning->setWordWrap(true);
	m_hex = new QPlainTextEdit(m_dataBox);
	m_hex->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
	m_hex->setLineWrapMode(QPlainTextEdit::NoWrap);
	m_hex->setMinimumHeight(m_hex->fontMetrics().lineSpacing() * 8);
	m_hex->setToolTip(tr("Hexadecimal bytes."));
	m_dataError = new QLabel(m_dataBox);
	m_dataError->setWordWrap(true);
	QPushButton* revert = new QPushButton(tr("Revert"), m_dataBox);
	revert->setToolTip(tr("Undo your changes to the card data."));
	QVBoxLayout* data = new QVBoxLayout(m_dataBox);
	data->setContentsMargins(0, 0, 0, 0);
	data->addWidget(warning);
	data->addWidget(m_hex);
	QHBoxLayout* dataBar = new QHBoxLayout();
	dataBar->addWidget(m_dataError, 1);
	dataBar->addWidget(revert);
	data->addLayout(dataBar);
	m_dataBox->setVisible(false);

	const auto side = [this]() {
		Side s{new QComboBox(this), new QComboBox(this), new QPushButton(tr("Browse..."), this)};
		s.art->addItem(tr("Current Design"));
		s.art->addItem(tr("Blank (White)"));
		s.browse->setToolTip(tr("Choose an image file for this side of the card."));
		s.fit->addItem(tr("Fill"), static_cast<int>(Fit::Fill));
		s.fit->addItem(tr("Fit"), static_cast<int>(Fit::Fit));
		s.fit->addItem(tr("Stretch"), static_cast<int>(Fit::Stretch));
		s.fit->setToolTip(tr("Fill: covers the whole card, cropping the edges of the image if needed.\n"
							 "Fit: shows the whole image, adding white borders if needed.\n"
							 "Stretch: resizes the image to the card's shape."));
		s.art->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		s.art->setMinimumContentsLength(24);
		return s;
	};
	m_front = side();
	m_back = side();
	QLabel* formats = new QLabel(tr("For best results use portrait images of 442 x 700 pixels; other sizes "
									"are scaled to the card, and landscape images are rotated. "
									"On printed cards, the card printer uses the 336 x 576 area starting at 63, 71"),
		this);
	formats->setWordWrap(true);

	m_veil = new QSlider(Qt::Horizontal, this);
	m_veil->setRange(0, 100);
	m_veil->setValue(70);
	m_veil->setToolTip(tr("Lightens the design behind the printed area so the text printed by the game stays readable."));
	m_veilLabel = new QLabel(this);
	m_guides = new QCheckBox(tr("Show Print Area"), this);
	m_guides->setToolTip(tr("Outlines where the game prints on the card."));

	QFormLayout* form = new QFormLayout();
	form->addRow(tr("Game:"), m_game);
	form->addRow(tr("Card:"), m_cardList);
	QHBoxLayout* dataRow = new QHBoxLayout();
	dataRow->addWidget(m_dataInfo, 1);
	dataRow->addWidget(m_dataEdit);
	form->addRow(tr("Card Data:"), dataRow);
	form->addRow(m_dataBox);
	for (const auto& [label, s] : {std::pair{tr("Front:"), m_front}, std::pair{tr("Back:"), m_back}})
	{
		QHBoxLayout* row = new QHBoxLayout();
		row->addWidget(s.art, 1);
		row->addWidget(s.fit);
		row->addWidget(s.browse);
		form->addRow(label, row);
	}
	form->addRow(QString(), formats);
	QHBoxLayout* veil = new QHBoxLayout();
	veil->addWidget(m_veil, 1);
	veil->addWidget(m_veilLabel);
	form->addRow(tr("Lighten Print Area:"), veil);
	form->addRow(QString(), m_guides);

	m_frontView = new QLabel(this);
	m_backView = new QLabel(this);
	const QSize view(ACCardFile::PANEL_W / 2, ACCardFile::PANEL_H / 2);
	for (QLabel* l : {m_frontView, m_backView})
	{
		l->setFixedSize(view);
		l->setAlignment(Qt::AlignCenter);
	}
	QHBoxLayout* views = new QHBoxLayout();
	views->addWidget(m_frontView, 0, Qt::AlignTop);
	views->addSpacing(12);
	views->addWidget(m_backView, 0, Qt::AlignTop);

	m_status = new QLabel(this);
	m_status->setWordWrap(true);

	QDialogButtonBox* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
	m_save = buttons->addButton(tr("Save"), QDialogButtonBox::AcceptRole);

	QVBoxLayout* left = new QVBoxLayout();
	left->addLayout(form);
	left->addStretch(1);
	left->addWidget(m_status);
	QHBoxLayout* top = new QHBoxLayout();
	top->addLayout(left, 1);
	top->addSpacing(12);
	top->addLayout(views);
	QVBoxLayout* layout = new QVBoxLayout(this);
	layout->addLayout(top);
	layout->addWidget(buttons);

	connect(m_game, &QComboBox::currentIndexChanged, this, [this]() {
		m_dir.clear(); // another game: its folder from the settings
		fillCards();
	});
	connect(m_cardList, &QComboBox::currentIndexChanged, this, &CardEditDialog::loadCard);
	connect(m_dataEdit, &QPushButton::toggled, this, [this](bool on) {
		m_dataBox->setVisible(on);
		adjustSize();
	});
	connect(m_hex, &QPlainTextEdit::textChanged, this, &CardEditDialog::parseHex);
	connect(revert, &QPushButton::clicked, this, [this]() { m_hex->setPlainText(hexDump(m_card.data)); });
	for (const Side& s : {m_front, m_back})
	{
		connect(s.art, &QComboBox::currentIndexChanged, this, &CardEditDialog::updatePreview);
		connect(s.fit, &QComboBox::currentIndexChanged, this, &CardEditDialog::updatePreview);
		connect(s.browse, &QPushButton::clicked, this, [this, s]() { chooseImage(s); });
	}
	connect(m_veil, &QSlider::valueChanged, this, &CardEditDialog::updatePreview);
	connect(m_guides, &QCheckBox::toggled, this, &CardEditDialog::updatePreview);
	connect(m_save, &QPushButton::clicked, this, &CardEditDialog::save);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	fillCards(card);
}

CardEditDialog::~CardEditDialog() = default;

std::string CardEditDialog::serial() const
{
	return m_game->currentData().toString().toStdString();
}

std::string CardEditDialog::cardPath() const
{
	const QString name = m_cardList->currentText();
	if (name.isEmpty())
		return {};
	const std::string dir = !m_dir.empty() ? m_dir :
	                                         ACCardReader::GetCardDirectory(serial(), Host::GetBaseStringSettingValue("CardReader", "Folder", ""));
	return Path::Combine(dir, name.toStdString());
}

bool CardEditDialog::printed() const
{
	const ACCardReader::ReaderInfo* info = ACCardReader::GetReaderInfo(serial());
	return info && info->media == ACCardReader::Media::Magnetic;
}

void CardEditDialog::fillCards(const std::string& select)
{
	const std::string dir = !m_dir.empty() ? m_dir :
	                                         ACCardReader::GetCardDirectory(serial(), Host::GetBaseStringSettingValue("CardReader", "Folder", ""));
	QSignalBlocker block(m_cardList);
	m_cardList->clear();
	for (const std::string& name : ACCardReader::ListCards(dir))
		m_cardList->addItem(QString::fromStdString(name));
	if (const int idx = m_cardList->findText(QString::fromStdString(select)); idx >= 0)
		m_cardList->setCurrentIndex(idx);
	loadCard();
}

void CardEditDialog::loadCard()
{
	m_card = {};
	m_loaded = false;
	m_notice.clear();
	const std::string path = cardPath();
	Error error;
	if (!path.empty() && !(m_loaded = ACCardFile::Load(path, &m_card, &error)))
		m_notice = tr("This card could not be read: %1").arg(QString::fromStdString(error.GetDescription()));
	m_dataInfo->setText(!m_loaded ? QString() : tr("%1 bytes").arg(m_card.data.size()));
	m_dataEdit->setEnabled(m_loaded);
	m_hex->setPlainText(m_loaded ? hexDump(m_card.data) : QString()); // parses it back into m_data
	for (QComboBox* combo : {m_front.art, m_back.art})
		combo->setCurrentIndex(KEEP);
	updatePreview();
}

// One line per IC card page (8 bytes), 16 bytes per line for magnetic tracks, each with its offset.
QString CardEditDialog::hexDump(const std::vector<u8>& data) const
{
	const size_t per_line = printed() ? 16 : 8;
	QString ret;
	for (size_t i = 0; i < data.size(); i += per_line)
	{
		ret += QStringLiteral("%1:").arg(i, 4, 16, QLatin1Char('0')).toUpper();
		for (size_t j = i; j < std::min(i + per_line, data.size()); j++)
			ret += QStringLiteral(" %1").arg(data[j], 2, 16, QLatin1Char('0')).toUpper();
		ret += QLatin1Char('\n');
	}
	return ret;
}

void CardEditDialog::parseHex()
{
	m_data.clear();
	m_data_ok = true;
	m_dataError->clear();
	const QStringList lines = m_hex->toPlainText().split(QLatin1Char('\n'));
	for (int n = 0; n < lines.size() && m_data_ok; n++)
	{
		const QString line = lines[n].section(QLatin1Char(':'), lines[n].contains(QLatin1Char(':')) ? 1 : 0);
		for (const QString& token : line.split(QLatin1Char(' '), Qt::SkipEmptyParts))
		{
			bool ok = false;
			const uint value = token.toUInt(&ok, 16);
			if (!ok || token.size() != 2)
			{
				m_dataError->setText(tr("Line %1: \"%2\" is not a valid byte. Use two hexadecimal digits per byte, such as 0A or FF.")
										 .arg(n + 1)
										 .arg(token));
				m_data_ok = false;
				break;
			}
			m_data.push_back(static_cast<u8>(value));
		}
	}
	if (m_data_ok && m_loaded && m_data.size() != m_card.data.size())
	{
		m_dataError->setText(tr("This card holds %1 bytes of data, but %2 were entered. Bytes can be changed, not added or removed.")
								 .arg(m_card.data.size())
								 .arg(m_data.size()));
		m_data_ok = false;
	}
	updatePreview();
}

void CardEditDialog::chooseImage(const Side& side)
{
	const QString path = QFileDialog::getOpenFileName(this, tr("Select Image"), m_image_dir,
		tr("Images (*.png *.jpg *.jpeg *.webp *.bmp);;All Files (*)"));
	if (path.isEmpty())
		return;
	m_image_dir = QFileInfo(path).absolutePath();
	m_sources.remove(path); // the file may have changed since it was last picked
	if (source(path).isNull())
	{
		QMessageBox::critical(this, tr("Select Image"), tr("This image could not be opened. Use a PNG, JPEG, WebP or BMP file."));
		return;
	}
	QSignalBlocker block(side.art);
	while (side.art->count() > PLAIN + 1)
		side.art->removeItem(PLAIN + 1);
	side.art->addItem(QFileInfo(path).fileName(), path);
	side.art->setItemData(PLAIN + 1, QDir::toNativeSeparators(path), Qt::ToolTipRole);
	side.art->setCurrentIndex(PLAIN + 1);
	updatePreview();
}

QImage CardEditDialog::source(const QString& path) const
{
	auto it = m_sources.find(path);
	if (it == m_sources.end())
	{
		RGBA8Image img;
		it = m_sources.insert(path, img.LoadFromFile(path.toUtf8().constData()) ? ToQImage(img) : QImage());
	}
	return *it;
}

// A side's art as it will be saved: null = plain white.
QImage CardEditDialog::art(const Side& side, bool front) const
{
	const int row = side.art->currentIndex();
	if (row <= KEEP)
		return ToQImage(front ? m_card.front : m_card.back);
	if (row == PLAIN)
		return {};
	const QImage src = source(side.art->currentData().toString());
	if (src.isNull())
		return {};
	QImage img = FitArt(src, static_cast<Fit>(side.fit->currentData().toInt()));
	if (front && printed())
		Veil(img, m_veil->value() / 100.0);
	return img;
}

void CardEditDialog::updatePreview()
{
	const bool print = printed();
	m_veil->setEnabled(print);
	m_guides->setEnabled(print);
	m_veilLabel->setText(print ? QStringLiteral("%1%").arg(m_veil->value()) : tr("Not available for IC cards"));
	for (const Side& s : {m_front, m_back})
		s.fit->setEnabled(s.art->currentIndex() > PLAIN);

	// In use: the reader saves the card again on eject, with what it was inserted with.
	const ACCardReader::Status st = ACCardReader::GetStatus();
	const std::string name(Path::GetFileName(cardPath()));
	const bool in_use = !name.empty() && st.serial == serial() &&
	                    (std::find(std::begin(st.cards), std::end(st.cards), name) != std::end(st.cards) ||
	                        std::find(std::begin(st.stacked), std::end(st.stacked), name) != std::end(st.stacked));
	const bool changed = m_front.art->currentIndex() != KEEP || m_back.art->currentIndex() != KEEP || (m_data_ok && m_data != m_card.data);
	m_save->setEnabled(m_loaded && changed && m_data_ok && !in_use);
	m_status->setText(in_use ? tr("This card is currently inserted in the card reader. Eject it before making changes.") : m_notice);

	if (!m_loaded)
	{
		m_frontView->clear();
		m_backView->clear();
		return;
	}
	ACCardFile::Card card;
	card.ink = m_card.ink;
	card.front = ToRGBA8(art(m_front, true));
	QImage face = ToQImage(ACCardFile::RenderFront(card));
	if (print && m_guides->isChecked())
	{
		QPainter p(&face);
		p.setPen(QPen(QColor(255, 0, 128), 2, Qt::DashLine));
		p.drawRect(ACCardFile::PRINT_X, ACCardFile::PRINT_Y, PRINT_W - 1, PRINT_H - 1);
	}
	const QImage back = art(m_back, false);
	m_frontView->setPixmap(QPixmap::fromImage(CardReaderSettingsWidget::renderCard(face).scaled(m_frontView->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
	m_backView->setPixmap(QPixmap::fromImage(CardReaderSettingsWidget::renderCard(back).scaled(m_backView->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
}

void CardEditDialog::save()
{
	if (m_data != m_card.data &&
		QMessageBox::question(this, tr("Edit Card"),
			tr("You changed the card's data. If it doesn't match what the game expects, the game may reject the card "
			   "or lose its progress.\n\nSave the card anyway? A backup of the current version will be created.")) != QMessageBox::Yes)
		return;
	const std::string path = cardPath();
	Error error;
	const std::string saved = ACCardReader::EditCard(path, m_data, ToRGBA8(art(m_front, true)), ToRGBA8(art(m_back, false)),
		Host::GetBaseBoolSettingValue("CardReader", "KeepOriginalBin", false), &error);
	if (saved.empty())
	{
		QMessageBox::critical(this, tr("Edit Card"), tr("The card could not be saved: %1").arg(QString::fromStdString(error.GetDescription())));
		return;
	}
	fillCards(std::string(Path::GetFileName(saved)));
	m_notice = tr("Card saved. A backup of the previous version was created in the backups folder.");
	updatePreview();
}

#include "moc_CardEditDialog.cpp"
