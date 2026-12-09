// KiekAn! – schneller Bildbetrachter
// Copyright (C) 2026 Carl Kliefert
// SPDX-License-Identifier: GPL-3.0-or-later

#include "BatchConvert.h"

#include "EditOps.h"
#include "ImageLoader.h"
#include "Media.h"
#include "Metadata.h"
#include "Ocr.h"
#include "OcrWorker.h"
#include "PdfExport.h"

#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QImageWriter>
#include <QPainter>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryFile>

#include <algorithm>

namespace BatchConvert {

QByteArray writerFormat(const QString &pathOrSuffix)
{
    QString s = QFileInfo(pathOrSuffix).suffix().toLower();
    if (s.isEmpty())
        s = pathOrSuffix.toLower();
    if (s == QLatin1String("jpg") || s == QLatin1String("jpeg"))
        return "jpeg";
    if (s == QLatin1String("tif") || s == QLatin1String("tiff"))
        return "tiff";
    if (s == QLatin1String("png") || s == QLatin1String("webp") || s == QLatin1String("bmp")
        || s == QLatin1String("avif") || s == QLatin1String("pdf"))
        return s.toLatin1();
    if (s == QLatin1String("heic") || s == QLatin1String("heif") || s == QLatin1String("hif"))
        return "heic";
    return {};
}

QStringList writableFormats()
{
    const auto supported = QImageWriter::supportedImageFormats();
    QStringList out;
    for (const QString &s : {QStringLiteral("jpg"), QStringLiteral("png"), QStringLiteral("webp"), QStringLiteral("tif"),
                             QStringLiteral("bmp"), QStringLiteral("avif"), QStringLiteral("heic")})
        if (supported.contains(writerFormat(s)))
            out << s;
    out << QStringLiteral("pdf");   // eigener Schreiber (PdfExport)
    return out;
}

namespace {

// Verkleinern nach den Optionen: auf eine längste Seite oder um einen Prozentsatz
QImage resized(const QImage &image, const Options &options)
{
    if (options.scalePercent > 0 && options.scalePercent < 100) {
        const QSize target(std::max(1, qRound(image.width() * options.scalePercent / 100.0)),
                           std::max(1, qRound(image.height() * options.scalePercent / 100.0)));
        return image.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    if (options.maxSize > 0)
        return EditOps::scaledToMax(image, options.maxSize);
    return image;
}

bool resizes(const Options &options)
{
    return (options.scalePercent > 0 && options.scalePercent < 100) || options.maxSize > 0;
}

// Seite für eine PDF: Bild wie bei der Umwandlung, dazu der in der Datei
// gespeicherte Text – oder, mit `searchable`, frisch erkannter.
PdfExport::Page pdfPage(const Item &item, const Options &options, QString *error)
{
    PdfExport::Page page;
    const LoadResult r = ImageLoader::decode(item.input, item.page, 200, true);
    if (r.image.isNull()) {
        *error = QStringLiteral("cannot read: %1").arg(r.error);
        return page;
    }
    try {
        page.image = EditOps::apply(r.image, options.operations, nullptr);
    } catch (const EditOps::Error &e) {
        *error = e.message;
        return page;
    }
    page.image = resized(page.image, options);
    if (!Media::isPdf(item.input))
        page.text = PdfExport::scaled(Metadata::readTextLayer(item.input), page.image.size());
    if (page.text.isEmpty() && options.searchable && Ocr::available()) {
        QTemporaryFile tmp(QDir::tempPath() + QStringLiteral("/kiekan-pdf-XXXXXX.png"));
        if (tmp.open() && page.image.save(&tmp, "png")) {
            tmp.close();
            OcrWorker::Job job;
            job.imageFile = tmp.fileName();
            job.options.words = true;
            const Ocr::Result ocr = OcrWorker::run(job);
            page.text.size = page.image.size();
            page.text.languages = ocr.languages;
            for (const Ocr::Word &w : ocr.words)
                page.text.words.append({w.box, w.text, w.line, w.para});
        }
    }
    return page;
}

} // namespace

Outcome combinePdf(const QList<Item> &items, const Options &options, const QString &output,
                   const std::function<bool(int)> &progress)
{
    if (QFileInfo(output).isSymLink())
        return {Outcome::Skipped, QStringLiteral("target is a symbolic link"), {}};
    if (QFileInfo::exists(output) && !options.overwrite)
        return {Outcome::Skipped, QStringLiteral("exists"), {}};
    if (!QDir().mkpath(QFileInfo(output).absolutePath()))
        return {Outcome::Failed, QStringLiteral("cannot create %1").arg(QFileInfo(output).absolutePath()), {}};
    int pages = 0;
    QStringList problems;
    const QString error = PdfExport::write(
        output, int(items.size()),
        [&](int i) {
            QString err;
            PdfExport::Page page = pdfPage(items.at(i), options, &err);
            if (!err.isEmpty())
                problems << QStringLiteral("%1: %2").arg(QFileInfo(items.at(i).input).fileName(), err);
            else
                ++pages;
            return page;
        },
        QFileInfo(output).completeBaseName(), progress);
    if (!error.isEmpty())
        return {Outcome::Failed, error, {}};
    return {Outcome::Converted, problems.join(QStringLiteral("; ")), QSize(pages, 0)};
}

namespace {
QString pathKey(const QString &path)
{
    const QFileInfo fi(path);
    const QString canonical = fi.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(fi.absoluteFilePath()) : canonical;
}
} // namespace

QList<Item> plan(const QStringList &inputs, const Options &options, const QStringList &outputNames)
{
    QList<Item> items;
    // Kein Ziel darf eine der Eingaben treffen (foto.png → foto.jpg, wenn
    // foto.jpg selbst umgewandelt wird) und keine zwei Ziele dürfen gleich sein.
    QSet<QString> taken;
    for (const QString &in : inputs)
        taken.insert(pathKey(in));
    const QDir outDir(options.outputDir);
    for (int i = 0; i < inputs.size(); ++i) {
        const QString &in = inputs.at(i);
        if (Media::isVideo(in))
            continue;
        int pages = 1;
        if (Media::isPdf(in)) {
            pages = std::max(1, Media::pdfPageCount(in));
        } else {
            QImageReader probe(in);
            if (!probe.supportsAnimation() && probe.imageCount() > 1)
                pages = probe.imageCount();
        }
        const QString name = outputNames.value(i).isEmpty() ? QFileInfo(in).completeBaseName() : outputNames.at(i);
        const QString suffix = QFileInfo(in).suffix().toLower();
        for (int page = 0; page < pages; ++page) {
            QString base = name;
            if (pages > 1)
                base += QStringLiteral("_page-%1").arg(page + 1);
            QString out = outDir.filePath(base + QLatin1Char('.') + options.format);
            for (int n = 1; taken.contains(pathKey(out)); ++n) {
                QString alt = base;
                if (!suffix.isEmpty())
                    alt += QLatin1Char('_') + suffix;
                if (n > 1)
                    alt += QLatin1Char('_') + QString::number(n);
                out = outDir.filePath(alt + QLatin1Char('.') + options.format);
            }
            taken.insert(pathKey(out));
            items.append({in, page, out});
        }
    }
    return items;
}

QString writeImage(const QImage &input, const QString &output, int quality, const QString &metadataSource)
{
    const QByteArray format = writerFormat(output);
    if (format == "pdf") {
        PdfExport::Page page;
        page.image = input;
        if (!metadataSource.isEmpty() && !Media::isPdf(metadataSource))
            page.text = PdfExport::scaled(Metadata::readTextLayer(metadataSource), input.size());
        return PdfExport::write(output, {page}, QFileInfo(output).completeBaseName());
    }
    if (format.isEmpty() || !QImageWriter::supportedImageFormats().contains(format))
        return QStringLiteral("unsupported output format: %1").arg(QFileInfo(output).suffix());

    QImage img = input;
    if (img.hasAlphaChannel() && (format == "jpeg" || format == "bmp")) {
        // Formate ohne Transparenz: auf weißen Grund legen statt schwarz.
        QImage flat(img.size(), QImage::Format_RGB32);
        flat.fill(Qt::white);
        QPainter p(&flat);
        p.drawImage(0, 0, img);
        p.end();
        img = flat;
    }

    Metadata::Snapshot meta;
    const bool heif = format == "heic" || format == "avif";
    if (!metadataSource.isEmpty() && !Media::isPdf(metadataSource) && format != "bmp") {
        if (heif)
            Metadata::attachForEncoder(img, metadataSource, ImageLoader::autoRotate());   // exiv2 schreibt kein HEIF
        else
            meta = Metadata::Snapshot::capture(metadataSource);
    }

    QSaveFile file(output);
    if (!file.open(QIODevice::WriteOnly))
        return QStringLiteral("cannot write %1: %2").arg(output, file.errorString());
    QImageWriter writer(&file, format);
    if (format == "jpeg" || format == "webp" || heif)
        writer.setQuality(std::clamp(quality, 1, 100));
    if (format == "png")
        writer.setCompression(1);
    if (!writer.write(img) || !file.commit())
        return QStringLiteral("cannot write %1: %2").arg(output, writer.errorString());
    // Ausrichtung nur zurücksetzen, wenn die Pixel beim Laden gedreht wurden.
    meta.applyTo(output, img.size(), ImageLoader::autoRotate());
    return {};
}

Outcome convert(const Item &item, const Options &options)
{
    // Ein Symlink als Ziel würde seine (womöglich fremde) Zieldatei ersetzen.
    if (QFileInfo(item.output).isSymLink())
        return {Outcome::Skipped, QStringLiteral("target is a symbolic link"), {}};
    if (QFileInfo::exists(item.output) && !options.overwrite)
        return {Outcome::Skipped, QStringLiteral("exists"), {}};
    if (QFileInfo(item.output).canonicalFilePath() == QFileInfo(item.input).canonicalFilePath())
        return {Outcome::Skipped, QStringLiteral("would replace its own source"), {}};
    if (!QDir().mkpath(QFileInfo(item.output).absolutePath()))
        return {Outcome::Failed, QStringLiteral("cannot create %1").arg(QFileInfo(item.output).absolutePath()), {}};

    if (writerFormat(item.output) == "pdf") {
        QString error;
        PdfExport::Page page = pdfPage(item, options, &error);
        if (error.isEmpty())
            error = PdfExport::write(item.output, {page}, QFileInfo(item.output).completeBaseName());
        if (!error.isEmpty())
            return {Outcome::Failed, error, {}};
        return {Outcome::Converted, {}, page.image.size()};
    }
    const LoadResult r = ImageLoader::decode(item.input, item.page, 200, true);
    if (r.image.isNull())
        return {Outcome::Failed, QStringLiteral("cannot read: %1").arg(r.error), {}};
    // PNG/TIFF ohne Bearbeitung: 16 Bit je Kanal erhalten, wenn das Original sie hat
    const QByteArray outFormat = writerFormat(item.output);
    if (r.deepColor && (outFormat == "png" || outFormat == "tiff") && options.operations.isEmpty()
        && !resizes(options) && item.page == 0) {
        const QImage deep = ImageLoader::readFullDepth(item.input);
        if (!deep.isNull()) {
            const QString error = writeImage(deep, item.output, options.quality, options.keepMetadata ? item.input : QString());
            if (!error.isEmpty())
                return {Outcome::Failed, error, {}};
            return {Outcome::Converted, {}, deep.size()};
        }
    }
    QImage img;
    try {
        img = EditOps::apply(r.image, options.operations, nullptr);
    } catch (const EditOps::Error &e) {
        return {Outcome::Failed, e.message, {}};
    }
    img = resized(img, options);
    const QString error = writeImage(img, item.output, options.quality, options.keepMetadata ? item.input : QString());
    if (!error.isEmpty())
        return {Outcome::Failed, error, {}};
    return {Outcome::Converted, {}, img.size()};
}

} // namespace BatchConvert
