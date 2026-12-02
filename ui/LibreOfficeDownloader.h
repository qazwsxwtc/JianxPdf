#pragma once

#include <QObject>
#include <QString>

class QFile;
class QNetworkAccessManager;
class QNetworkReply;

// 从 LibreOffice 官方下载站取「最新稳定版」的 Windows x64 安装包（MSI）。
//
// 两步走：
//   1) 读 https://download.documentfoundation.org/libreoffice/stable/ 的目录页，
//      从里面的版本目录挑版本号最大的一个；
//   2) 按固定命名规则拼出 win/x86_64 下的 MSI 地址并下载。
// 全程异步，进度和结果都走信号；下载到用户「下载」目录，重名自动加 _2/_3。
class LibreOfficeDownloader : public QObject {
    Q_OBJECT

public:
    explicit LibreOfficeDownloader(QObject* parent = nullptr);
    ~LibreOfficeDownloader() override;

    void start();
    void cancel();
    bool running() const { return running_; }

    QString version() const { return version_; }
    QString filePath() const { return filePath_; }

    // 从 stable/ 目录页 HTML 里挑最大版本号；公开出来给冒烟测试，避免测试真的联网
    static QString latestVersionFromIndex(const QString& html);
    // 官方 Windows x64 安装包 URL
    static QString installerUrl(const QString& version);

signals:
    void status(const QString& text);
    void progress(qint64 received, qint64 total);
    // 下载完成：filePath 是本地 MSI，version 是 LibreOffice 版本号
    void finished(const QString& filePath, const QString& version);
    // 查询/下载失败，或用户取消（reason = "已取消下载"）
    void failed(const QString& reason);

private:
    void fetchVersion();
    void handleIndex(QNetworkReply* reply);
    void startDownload();
    void handleDownloadFinished();
    void finishOk();
    void finishFail(const QString& reason);
    void closeFile();
    QString targetDir() const;

    QNetworkAccessManager* net_ = nullptr;
    QNetworkReply* indexReply_ = nullptr;
    QNetworkReply* downloadReply_ = nullptr;
    QFile* file_ = nullptr;
    QString version_;
    QString filePath_;
    bool running_ = false;
    bool cancelled_ = false;
    bool done_ = false;
    bool writeFailed_ = false;
};
