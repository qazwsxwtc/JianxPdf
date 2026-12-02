#include "LibreOfficeDownloader.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>
#include <QVersionNumber>

#include "I18nUi.h"

namespace {

// 官方 stable/ 目录：里面一个版本一个子目录，取版本号最大的那个
constexpr const char* kIndexUrl =
    "https://download.documentfoundation.org/libreoffice/stable/";
// 下载站前缀，后面按 <版本>/win/x86_64/<文件名> 拼
constexpr const char* kDownloadRoot =
    "https://download.documentfoundation.org/libreoffice/stable/";

// MSI 是 OLE 复合文档，文件头固定这 8 个字节；拿到 HTML 错误页时靠它识别
const char kMsiMagic[] = "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1";

QString humanMb(qint64 bytes) {
    return QString::number(static_cast<double>(bytes) / (1024.0 * 1024.0), 'f', 1);
}

}  // namespace

LibreOfficeDownloader::LibreOfficeDownloader(QObject* parent)
    : QObject(parent), net_(new QNetworkAccessManager(this)) {}

LibreOfficeDownloader::~LibreOfficeDownloader() {
    // 窗口关闭时可能还在下载：断掉信号再停，避免回调打到已销毁的界面
    disconnect(this);
    if (indexReply_ != nullptr) indexReply_->abort();
    if (downloadReply_ != nullptr) downloadReply_->abort();
    closeFile();
    if (running_ && !filePath_.isEmpty()) QFile::remove(filePath_);
}

QString LibreOfficeDownloader::latestVersionFromIndex(const QString& html) {
    // 目录页里是 <a href="26.8.3/">26.8.3/</a> 这种形式；只认 x.y.z/，再按数字逐段比大小
    static const QRegularExpression re(QStringLiteral("\\b([0-9]+\\.[0-9]+\\.[0-9]+)/"));
    QString best;
    QVersionNumber bestVersion;
    auto it = re.globalMatch(html);
    while (it.hasNext()) {
        const QString candidate = it.next().captured(1);
        const QVersionNumber version = QVersionNumber::fromString(candidate);
        if (version.isNull()) continue;
        if (best.isEmpty() || QVersionNumber::compare(version, bestVersion) > 0) {
            best = candidate;
            bestVersion = version;
        }
    }
    return best;
}

QString LibreOfficeDownloader::installerUrl(const QString& version) {
    return QString::fromLatin1(kDownloadRoot) + version +
           QStringLiteral("/win/x86_64/LibreOffice_") + version +
           QStringLiteral("_Win_x86-64.msi");
}

void LibreOfficeDownloader::start() {
    if (running_) return;
    running_ = true;
    cancelled_ = false;
    done_ = false;
    writeFailed_ = false;
    version_.clear();
    filePath_.clear();
    fetchVersion();
}

void LibreOfficeDownloader::cancel() {
    if (!running_ || done_) return;
    cancelled_ = true;
    emit status(TR("正在取消下载…"));
    if (indexReply_ != nullptr) {
        indexReply_->abort();
        return;
    }
    if (downloadReply_ != nullptr) {
        downloadReply_->abort();
        return;
    }
    finishFail(TR("已取消下载"));
}

QString LibreOfficeDownloader::targetDir() const {
    QString dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (dir.isEmpty()) dir = QDir::tempPath();
    return dir;
}

void LibreOfficeDownloader::fetchVersion() {
    emit status(TR("正在查询 LibreOffice 最新版本…"));

    QNetworkRequest request{QUrl(QString::fromLatin1(kIndexUrl))};
    request.setRawHeader("User-Agent", "Pdf-Toolkit");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(20000);

    indexReply_ = net_->get(request);
    connect(indexReply_, &QNetworkReply::finished, this, [this] {
        QNetworkReply* reply = indexReply_;
        indexReply_ = nullptr;
        if (reply == nullptr) return;
        reply->deleteLater();
        handleIndex(reply);
    });
}

void LibreOfficeDownloader::handleIndex(QNetworkReply* reply) {
    if (done_) return;
    if (cancelled_) {
        finishFail(TR("已取消下载"));
        return;
    }
    if (reply->error() != QNetworkReply::NoError) {
        finishFail(TR("查询最新版本失败：") + reply->errorString());
        return;
    }

    version_ = latestVersionFromIndex(QString::fromUtf8(reply->readAll()));
    if (version_.isEmpty()) {
        finishFail(TR("无法从 LibreOffice 官网解析最新版本号"));
        return;
    }
    startDownload();
}

void LibreOfficeDownloader::startDownload() {
    const QString dir = targetDir();
    if (!QDir().mkpath(dir)) {
        finishFail(TR("无法创建下载目录：") + dir);
        return;
    }

    // 重名不覆盖：LibreOffice_26.8.3_Win_x86-64.msi、..._2.msi、..._3.msi
    const QString base = QStringLiteral("LibreOffice_") + version_ +
                         QStringLiteral("_Win_x86-64");
    QString path = QDir(dir).filePath(base + QStringLiteral(".msi"));
    for (int i = 2; QFileInfo::exists(path); ++i) {
        path = QDir(dir).filePath(base + QStringLiteral("_%1.msi").arg(i));
    }
    filePath_ = path;

    file_ = new QFile(path, this);
    if (!file_->open(QIODevice::WriteOnly)) {
        const QString why = file_->errorString();
        closeFile();
        finishFail(TR("无法写入下载文件：") + why);
        return;
    }

    emit status(TR("正在下载 LibreOffice %1 安装包…").arg(version_));

    QNetworkRequest request{QUrl(installerUrl(version_))};
    request.setRawHeader("User-Agent", "Pdf-Toolkit");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    // 这是"多久没收到数据算超时"，不是总下载时长；大文件慢网也不会被误杀
    request.setTransferTimeout(60000);

    downloadReply_ = net_->get(request);
    connect(downloadReply_, &QNetworkReply::readyRead, this, [this] {
        if (downloadReply_ == nullptr || file_ == nullptr) return;
        const QByteArray chunk = downloadReply_->readAll();
        if (!chunk.isEmpty() && file_->write(chunk) != chunk.size()) {
            writeFailed_ = true;
            downloadReply_->abort();
        }
    });
    connect(downloadReply_, &QNetworkReply::downloadProgress, this,
            [this](qint64 received, qint64 total) { emit progress(received, total); });
    connect(downloadReply_, &QNetworkReply::finished, this,
            &LibreOfficeDownloader::handleDownloadFinished);
}

void LibreOfficeDownloader::handleDownloadFinished() {
    if (done_) return;
    QNetworkReply* reply = downloadReply_;
    downloadReply_ = nullptr;
    if (reply != nullptr) reply->deleteLater();

    if (cancelled_) {
        finishFail(TR("已取消下载"));
        return;
    }
    if (writeFailed_) {
        finishFail(TR("写入下载文件失败"));
        return;
    }
    if (reply == nullptr) {
        finishFail(TR("下载连接已断开"));
        return;
    }
    if (reply->error() != QNetworkReply::NoError) {
        finishFail(TR("下载失败：") + reply->errorString());
        return;
    }

    if (file_ != nullptr) {
        // 收尾时再读一次：readyRead 与 finished 之间可能还有一小段数据
        const QByteArray rest = reply->readAll();
        if (!rest.isEmpty() && file_->write(rest) != rest.size()) {
            finishFail(TR("写入下载文件失败"));
            return;
        }
        const bool flushed = file_->flush();
        const qint64 size = file_->size();
        const bool fileError = (!flushed || file_->error() != QFileDevice::NoError);
        closeFile();
        if (fileError) {
            finishFail(TR("写入下载文件失败"));
            return;
        }
        if (size <= 0) {
            finishFail(TR("下载到的文件为空"));
            return;
        }
    }

    // 服务器 404/跳转到 HTML 页时 Qt 也可能走到这里，验一下 MSI 文件头更稳
    QFile check(filePath_);
    if (!check.open(QIODevice::ReadOnly)) {
        finishFail(TR("无法校验下载的文件：") + check.errorString());
        return;
    }
    const QByteArray head = check.read(8);
    if (head != QByteArray(kMsiMagic, 8)) {
        finishFail(TR("下载到的文件不是有效的 MSI 安装包"));
        return;
    }
    finishOk();
}

void LibreOfficeDownloader::finishOk() {
    if (done_) return;
    done_ = true;
    running_ = false;
    closeFile();
    emit status(TR("下载完成：") + filePath_);
    emit finished(filePath_, version_);
}

void LibreOfficeDownloader::finishFail(const QString& reason) {
    if (done_) return;
    done_ = true;
    running_ = false;
    closeFile();
    if (!filePath_.isEmpty()) {
        QFile::remove(filePath_);
        filePath_.clear();
    }
    emit status(reason);
    emit failed(reason);
}

void LibreOfficeDownloader::closeFile() {
    if (file_ == nullptr) return;
    file_->close();
    delete file_;
    file_ = nullptr;
}
