// SPDX-FileCopyrightText: 2015-2025 Alexey Rochev
// SPDX-FileCopyrightText: 2022 Alex <tabell@users.noreply.github.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "addtorrentdialog.h"

#include <array>
#include <stdexcept>

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include <KMessageWidget>

#include <fmt/format.h>

#include "addtorrenthelpers.h"
#include "fileutils.h"
#include "formatutils.h"
#include "magnetlinkparser.h"
#include "settings.h"
#include "stdutils.h"
#include "torrentfileparser.h"
#include "coroutines/threadpool.h"
#include "log/log.h"
#include "rpc/rpc.h"
#include "rpc/serversettings.h"
#include "rpc/torrent.h"
#include "ui/widgets/editlabelswidget.h"
#include "ui/widgets/torrentremotedirectoryselectionwidget.h"
#include "ui/widgets/torrentfilesview.h"
#include "ui/widgets/torrentnameedit.h"

#include "localtorrentfilesmodel.h"

namespace tremotesf {
    namespace {
        constexpr std::array priorityComboBoxItems{
            TorrentData::Priority::High, TorrentData::Priority::Normal, TorrentData::Priority::Low
        };

        constexpr std::array contentLayoutComboBoxItems{
            Settings::TorrentContentLayout::Original,
            Settings::TorrentContentLayout::CreateSubfolder,
            Settings::TorrentContentLayout::NoSubfolder
        };

        TorrentData::Priority priorityFromComboBoxIndex(int index) {
            if (index == -1) {
                return TorrentData::Priority::Normal;
            }
            return priorityComboBoxItems.at(static_cast<size_t>(index));
        }

        int rowForWidget(QFormLayout* layout, QWidget* widget) {
            int row{};
            QFormLayout::ItemRole role{};
            layout->getWidgetPosition(widget, &row, &role);
            if (row == -1) {
                throw std::logic_error(fmt::format("Did not find widget {} in layout {}", *widget, *layout));
            }
            return row;
        }

        Rpc::DeleteFileMode determineDeleteFileMode(const AddTorrentDialog::AddTorrentParametersWidgets& widgets) {
            if (!widgets.deleteTorrentFileGroupBox || !widgets.moveTorrentFileToTrashCheckBox) {
                return Rpc::DeleteFileMode::No;
            }
            if (!widgets.deleteTorrentFileGroupBox->isChecked()) {
                return Rpc::DeleteFileMode::No;
            }
            if (widgets.moveTorrentFileToTrashCheckBox->isChecked()) {
                return Rpc::DeleteFileMode::MoveToTrash;
            }
            return Rpc::DeleteFileMode::Delete;
        }
    }

    AddTorrentDialog::AddTorrentDialog(Rpc* rpc, std::variant<FileParams, UrlParams> params, QWidget* parent)
        : QDialog(parent),
          mRpc(rpc),
          mParams(std::move(params)),
          mFilesModel(isAddingFile() ? new LocalTorrentFilesModel(this) : nullptr) {
        setupUi();

        QSize size(512, 0);
        if (isAddingFile()) {
            size.setHeight(512);
        }
        resize(sizeHint().expandedTo(size));

        if (isAddingFile()) {
            mParseTorrentFileCoroutineScope.launch(parseTorrentFile());
        }
    }

    void AddTorrentDialog::accept() {
        if (isAddingFile()) {
            if (!checkIfTorrentFileExists()) {
                // Servers that can set file paths of a new torrent rename its files atomically,
                // otherwise files are renamed one by one after adding the torrent
                const bool canSetFilePaths = mRpc->serverSettings()->serverCapabilities().canSetFilePaths();
                mRpc->addTorrentFile(
                    std::get<FileParams>(mParams).filePath,
                    mAddTorrentParametersWidgets.downloadDirectoryWidget->path(),
                    mFilesModel->unwantedFiles(),
                    mFilesModel->highPriorityFiles(),
                    mFilesModel->lowPriorityFiles(),
                    canSetFilePaths ? std::map<QString, QString>{} : mFilesModel->renamedFiles(),
                    canSetFilePaths ? mFilesModel->filePaths() : std::vector<std::optional<QString>>{},
                    priorityFromComboBoxIndex(mAddTorrentParametersWidgets.priorityComboBox->currentIndex()),
                    mAddTorrentParametersWidgets.startTorrentCheckBox->isChecked(),
                    determineDeleteFileMode(mAddTorrentParametersWidgets),
                    mEditLabelsWidget->enabledLabels()
                );
            }
        } else {
            QStringList urls = mTorrentLinkTextField->toPlainText().split('\n', Qt::SkipEmptyParts);
            parseMagnetLinksAndCheckIfTorrentsExist(urls);
            if (!urls.empty()) {
                mRpc->addTorrentLinks(
                    std::move(urls),
                    mAddTorrentParametersWidgets.downloadDirectoryWidget->path(),
                    priorityFromComboBoxIndex(mAddTorrentParametersWidgets.priorityComboBox->currentIndex()),
                    mAddTorrentParametersWidgets.startTorrentCheckBox->isChecked(),
                    mEditLabelsWidget->enabledLabels()
                );
            }
        }
        const auto settings = Settings::instance();
        if (settings->get_rememberOpenTorrentDir() && isAddingFile()) {
            settings->set_lastOpenTorrentDirectory(QFileInfo(std::get<FileParams>(mParams).filePath).path());
        }
        if (settings->get_rememberAddTorrentParameters()) {
            mAddTorrentParametersWidgets.saveToSettings();
        }
        QDialog::accept();
    }

    AddTorrentDialog::AddTorrentParametersWidgets
    AddTorrentDialog::createAddTorrentParametersWidgets(bool forTorrentFile, QFormLayout* layout, Rpc* rpc) {
        const auto parameters = getAddTorrentParameters(rpc);

        auto* const downloadDirectoryWidget = new TorrentDownloadDirectoryDirectorySelectionWidget{};
        downloadDirectoryWidget->setup(parameters.downloadDirectory, rpc);
        //: Input field's label
        layout->addRow(qApp->translate("tremotesf", "Download directory:"), downloadDirectoryWidget);

        auto* const priorityComboBox = new QComboBox{};
        priorityComboBox->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        for (const auto priority : priorityComboBoxItems) {
            switch (priority) {
            case TorrentData::Priority::High:
                //: Torrent's loading priority
                priorityComboBox->addItem(qApp->translate("tremotesf", "High"));
                break;
            case TorrentData::Priority::Normal:
                //: Torrent's loading priority
                priorityComboBox->addItem(qApp->translate("tremotesf", "Normal"));
                break;
            case TorrentData::Priority::Low:
                //: Torrent's loading priority
                priorityComboBox->addItem(qApp->translate("tremotesf", "Low"));
                break;
            }
        }
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        priorityComboBox->setCurrentIndex(indexOfCasted<int>(priorityComboBoxItems, parameters.priority).value());
        //: Combo box label
        layout->addRow(qApp->translate("tremotesf", "Torrent priority:"), priorityComboBox);

        QComboBox* contentLayoutComboBox{};
        QWidget* contentLayoutLabel{};
        if (forTorrentFile) {
            contentLayoutComboBox = new QComboBox{};
            contentLayoutComboBox->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
            for (const auto contentLayout : contentLayoutComboBoxItems) {
                switch (contentLayout) {
                case Settings::TorrentContentLayout::Original:
                    //: Content layout of added torrent: files are laid out as in the torrent file
                    contentLayoutComboBox->addItem(qApp->translate("tremotesf", "Original"));
                    break;
                case Settings::TorrentContentLayout::CreateSubfolder:
                    //: Content layout of added torrent: a torrent with a single file gets a folder for it
                    contentLayoutComboBox->addItem(qApp->translate("tremotesf", "Create subfolder"));
                    break;
                case Settings::TorrentContentLayout::NoSubfolder:
                    //: Content layout of added torrent: files are not put into the torrent's top-level folder
                    contentLayoutComboBox->addItem(qApp->translate("tremotesf", "Don't create subfolder"));
                    break;
                }
            }
            contentLayoutComboBox->setCurrentIndex(
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                indexOfCasted<int>(contentLayoutComboBoxItems, parameters.contentLayout).value()
            );
            //: Combo box label
            layout->addRow(qApp->translate("tremotesf", "Content layout:"), contentLayoutComboBox);
            contentLayoutLabel = layout->labelForField(contentLayoutComboBox);
        }

        auto* const startTorrentCheckBox =
            new QCheckBox(qApp->translate("tremotesf", "Start downloading after adding"));
        startTorrentCheckBox->setChecked(parameters.startAfterAdding);
        layout->addRow(startTorrentCheckBox);

        QGroupBox* deleteTorrentFileGroupBox{};
        QCheckBox* moveTorrentFileToTrashCheckBox{};
        if (forTorrentFile) {
            deleteTorrentFileGroupBox = new QGroupBox(qApp->translate("tremotesf", "Delete .torrent file"));
            layout->addWidget(deleteTorrentFileGroupBox);
            deleteTorrentFileGroupBox->setCheckable(true);
            const auto groupBoxLayout = new QVBoxLayout(deleteTorrentFileGroupBox);
            moveTorrentFileToTrashCheckBox = new QCheckBox(qApp->translate("tremotesf", "Move .torrent file to trash"));
            groupBoxLayout->addWidget(moveTorrentFileToTrashCheckBox);

            deleteTorrentFileGroupBox->setChecked(parameters.deleteTorrentFile);
            moveTorrentFileToTrashCheckBox->setChecked(parameters.moveTorrentFileToTrash);
            layout->addRow(deleteTorrentFileGroupBox);
        }

        return {
            .downloadDirectoryWidget = downloadDirectoryWidget,
            .priorityComboBox = priorityComboBox,
            .startTorrentCheckBox = startTorrentCheckBox,
            .deleteTorrentFileGroupBox = deleteTorrentFileGroupBox,
            .moveTorrentFileToTrashCheckBox = moveTorrentFileToTrashCheckBox,
            .contentLayoutComboBox = contentLayoutComboBox,
            .contentLayoutLabel = contentLayoutLabel
        };
    }

    bool AddTorrentDialog::isAddingFile() const { return std::holds_alternative<FileParams>(mParams); }

    void AddTorrentDialog::setupUi() {
        if (isAddingFile()) {
            //: Dialog title
            setWindowTitle(qApp->translate("tremotesf", "Add Torrent File"));
        } else {
            //: Dialog title
            setWindowTitle(qApp->translate("tremotesf", "Add Torrent Link"));
        }

        auto layout = new QFormLayout(this);
        layout->setSizeConstraint(QLayout::SetMinAndMaxSize);
        layout->setFieldGrowthPolicy(QFormLayout::FieldGrowthPolicy::AllNonFixedFieldsGrow);

        mMessageWidget = new KMessageWidget(this);
        mMessageWidget->setCloseButtonVisible(false);
        mMessageWidget->hide();
        layout->addRow(mMessageWidget);

        if (isAddingFile()) {
            mTorrentFilePathTextField = new QLineEdit(std::get<FileParams>(mParams).filePath, this);
            mTorrentFilePathTextField->setReadOnly(true);
            //: Input field's label
            layout->addRow(qApp->translate("tremotesf", "Torrent file:"), mTorrentFilePathTextField);
        } else {
            mTorrentLinkTextField = new QPlainTextEdit(std::get<UrlParams>(mParams).urls.join('\n'), this);
            mTorrentLinkTextField->textCursor().setPosition(0);
            //: Input field's label
            layout->addRow(qApp->translate("tremotesf", "Torrent link:"), mTorrentLinkTextField);
            QObject::connect(
                mTorrentLinkTextField,
                &QPlainTextEdit::textChanged,
                this,
                &AddTorrentDialog::canAcceptUpdate
            );
        }

        mAddTorrentParametersWidgets = createAddTorrentParametersWidgets(isAddingFile(), layout, mRpc);

        mFreeSpaceLabel = new QLabel(this);
        QObject::connect(
            mAddTorrentParametersWidgets.downloadDirectoryWidget,
            &RemoteDirectorySelectionWidget::pathChanged,
            this,
            [=, this] { onDownloadDirectoryPathChanged(mAddTorrentParametersWidgets.downloadDirectoryWidget->path()); }
        );
        onDownloadDirectoryPathChanged(mAddTorrentParametersWidgets.downloadDirectoryWidget->path());
        layout->insertRow(
            rowForWidget(layout, mAddTorrentParametersWidgets.downloadDirectoryWidget) + 1,
            nullptr,
            mFreeSpaceLabel
        );

        if (isAddingFile()) {
            mNameEdit = new TorrentNameEdit(mFilesModel, this);
            layout->insertRow(
                rowForWidget(layout, mFreeSpaceLabel) + 1,
                //: Input field's label, name of torrent's top-level folder or file, which renames them
                qApp->translate("tremotesf", "Name:"),
                mNameEdit
            );
            QObject::connect(mNameEdit, &TorrentNameEdit::stateChanged, this, [this] {
                updateNameEdit();
                canAcceptUpdate();
            });

            mTorrentFilesView = new TorrentFilesView(mFilesModel, mRpc);
            layout->insertRow(rowForWidget(layout, mNameEdit) + 1, mTorrentFilesView);
            QObject::connect(
                mAddTorrentParametersWidgets.contentLayoutComboBox,
                &QComboBox::currentIndexChanged,
                this,
                &AddTorrentDialog::updateContentLayout
            );
        }

        mEditLabelsGroupBox = new QGroupBox(qApp->translate("tremotesf", "Labels"), this);
        layout->addRow(mEditLabelsGroupBox);
        auto labelsGroupBoxLayout = new QVBoxLayout(mEditLabelsGroupBox);
        mEditLabelsWidget = new EditLabelsWidget({}, mRpc, this);
        labelsGroupBoxLayout->addWidget(mEditLabelsWidget);

        if (!isAddingFile()) {
            layout->addItem(new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::Expanding));
        }

        mDialogButtonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        QObject::connect(mDialogButtonBox, &QDialogButtonBox::accepted, this, [this] {
            if (!mEditLabelsWidget->comboBoxHasFocus()) {
                accept();
            }
        });
        QObject::connect(mDialogButtonBox, &QDialogButtonBox::rejected, this, &AddTorrentDialog::reject);
        layout->addRow(mDialogButtonBox);

        QObject::connect(mRpc, &Rpc::connectedChanged, this, &AddTorrentDialog::updateUi);
        QObject::connect(
            mAddTorrentParametersWidgets.downloadDirectoryWidget,
            &RemoteDirectorySelectionWidget::pathChanged,
            this,
            &AddTorrentDialog::canAcceptUpdate
        );

        // If call updateUi() right now and need to show messageWidget, it will be
        // shown without animation, because we are not visible yet
        // Call it at the next available event loop iteration
        QTimer::singleShot(0, this, &AddTorrentDialog::updateUi);
    }

    void AddTorrentDialog::updateUi() {
        const bool enabled = mRpc->isConnected() && (mFilesModel ? mFilesModel->isLoaded() : true);
        if (enabled) {
            // Update parameters which initial values depend on server state
            const auto parameters = getAddTorrentParameters(mRpc);
            mAddTorrentParametersWidgets.downloadDirectoryWidget->resetPath(parameters.downloadDirectory);
            mAddTorrentParametersWidgets.startTorrentCheckBox->setChecked(parameters.startAfterAdding);
        }

        for (int i = 1, max = layout()->count(); i < max; ++i) {
            auto* const widget = layout()->itemAt(i)->widget();
            if (widget) {
                widget->setEnabled(enabled);
            }
        }

        mAddTorrentParametersWidgets.startTorrentCheckBox->setEnabled(enabled);

        if (mNameEdit) {
            updateNameEdit();
        }

        if (enabled) {
            if (mMessageWidget->isShowAnimationRunning()) {
                mMessageWidget->hide();
            } else {
                mMessageWidget->animatedHide();
            }
            mMessageWidget->animatedHide();
        } else if (mFilesModel && !mFilesModel->isLoaded()) {
            mMessageWidget->setMessageType(KMessageWidget::Information);
            //: Placeholder shown when torrent file is being read/parsed
            mMessageWidget->setText(qApp->translate("tremotesf", "Loading"));
            mMessageWidget->animatedShow();
        } else {
            mMessageWidget->setMessageType(KMessageWidget::Warning);
            //: Server connection status
            mMessageWidget->setText(qApp->translate("tremotesf", "Disconnected"));
            mMessageWidget->animatedShow();
        }

        mEditLabelsGroupBox->setVisible(
            mRpc->isConnected() ? mRpc->serverSettings()->serverCapabilities().hasLabelsProperty() : true
        );

        mAddTorrentParametersWidgets.updateContentLayoutVisibility(mRpc);
        updateContentLayout();

        canAcceptUpdate();
    }

    void AddTorrentDialog::updateContentLayout() {
        if (!mFilesModel) {
            return;
        }
        const bool canSetFilePaths =
            mRpc->isConnected() && mRpc->serverSettings()->serverCapabilities().canSetFilePaths();
        mFilesModel->setContentLayout(
            canSetFilePaths ? mAddTorrentParametersWidgets.contentLayout() : Settings::TorrentContentLayout::Original
        );
        if (mRpc->isConnected() && !canSetFilePaths) {
            mFilesModel->discardSetFilePaths();
        }
    }

    void AddTorrentDialog::updateNameEdit() {
        // Name renames files, so it is shown only if the server can set file paths of added torrents
        const bool visible = !mRpc->isConnected() || mRpc->serverSettings()->serverCapabilities().canSetFilePaths();
        mNameEdit->setVisible(visible);
        static_cast<QFormLayout*>(layout())->labelForField(mNameEdit)->setVisible(visible);
        mNameEdit->setEnabled(mRpc->isConnected() && mFilesModel->isLoaded() && mNameEdit->hasTitle());
    }

    void AddTorrentDialog::canAcceptUpdate() {
        bool can = mRpc->isConnected() && (mFilesModel ? mFilesModel->isLoaded() : true);
        if (mTorrentLinkTextField && mTorrentLinkTextField->document()->isEmpty()) {
            can = false;
        }
        if (mAddTorrentParametersWidgets.downloadDirectoryWidget->path().isEmpty()) {
            can = false;
        }
        if (mNameEdit && !mNameEdit->isHidden() && mNameEdit->hasError()) {
            can = false;
        }
        mDialogButtonBox->button(QDialogButtonBox::Ok)->setEnabled(can);
    }

    void AddTorrentDialog::saveState() {
        if (mTorrentFilesView) {
            mTorrentFilesView->saveState();
        }
    }

    void AddTorrentDialog::onDownloadDirectoryPathChanged(QString path) {
        mFreeSpaceLabel->hide();
        mFreeSpaceLabel->clear();
        mFreeSpaceCoroutineScope.cancelAll();
        if (!path.isEmpty()) {
            mFreeSpaceCoroutineScope.launch(getFreeSpaceForPath(std::move(path)));
        }
    }

    Coroutine<> AddTorrentDialog::getFreeSpaceForPath(QString path) {
        const auto freeSpace = co_await mRpc->getFreeSpaceForPath(std::move(path));
        if (freeSpace) {
            mFreeSpaceLabel->setText(
                //: %1 is a amount of free space in a directory, e.g. 1 GiB
                qApp->translate("tremotesf", "Free space: %1").arg(formatutils::formatByteSize(*freeSpace))
            );
        } else {
            mFreeSpaceLabel->setText(qApp->translate("tremotesf", "Error getting free space"));
        }
        mFreeSpaceLabel->show();
    }

    Coroutine<> AddTorrentDialog::parseTorrentFile() {
        const auto& filePath = std::get<FileParams>(mParams).filePath;
        try {
            info().log("Parsing torrent file {}", filePath);
            auto torrentFile = co_await runOnThreadPool(&tremotesf::parseTorrentFile, filePath);
            info().log("Parsed, result = {}", torrentFile);
            mTorrentFileInfoHashAndTrackers =
                std::pair{std::move(torrentFile.infoHashV1), std::move(torrentFile.trackers)};
            if (checkIfTorrentFileExists()) {
                if (isAddingFile()) {
                    co_await deleteTorrentFileIfEnabled();
                }
                close();
                co_return;
            }
            co_await mFilesModel->load(std::move(torrentFile));
            updateUi();
        } catch (const bencode::Error& e) {
            warning().logWithException(e, "Failed to parse torrent file {}", filePath);
            showTorrentParsingError(bencodeErrorString(e.type()));
            close();
        }
    }

    void AddTorrentDialog::showTorrentParsingError(const QString& errorString) {
        auto* const messageBox = new QMessageBox(
            QMessageBox::Critical,
            //: Dialog title
            qApp->translate("tremotesf", "Error"),
            errorString,
            QMessageBox::Close,
            parentWidget()
        );
        messageBox->setAttribute(Qt::WA_DeleteOnClose);
        messageBox->show();
    }

    void AddTorrentDialog::parseMagnetLinksAndCheckIfTorrentsExist(QStringList& urls) {
        auto toErase = std::ranges::remove_if(urls, [&](const QString& url) {
            try {
                info().log("Parsing {} as a magnet link", url);
                auto magnetLink = tremotesf::parseMagnetLink(QUrl(url));
                info().log("Parsed, result = {}", magnetLink);
                auto* const torrent = mRpc->torrentByHash(magnetLink.infoHashV1);
                if (torrent) {
                    createAskForMergingTrackersDialog(torrent, std::move(magnetLink.trackers), parentWidget())->show();
                    return true;
                }
            } catch (const std::runtime_error& e) {
                warning().logWithException(e, "Failed to parse {} as a magnet link", url);
            }
            return false;
        });
        if (!toErase.empty()) {
            urls.erase(toErase.begin(), toErase.end());
        }
    }

    bool AddTorrentDialog::checkIfTorrentFileExists() {
        if (!mTorrentFileInfoHashAndTrackers.has_value()) return false;
        auto& [infoHashV1, trackers] = *mTorrentFileInfoHashAndTrackers;
        auto* const torrent = mRpc->torrentByHash(infoHashV1);
        if (torrent) {
            createAskForMergingTrackersDialog(torrent, std::move(trackers), parentWidget())->show();
            return true;
        }
        return false;
    }

    Coroutine<> AddTorrentDialog::deleteTorrentFileIfEnabled() {
        const auto deleteFileMode = determineDeleteFileMode(mAddTorrentParametersWidgets);
        if (deleteFileMode == Rpc::DeleteFileMode::No) {
            co_return;
        }
        co_await runOnThreadPool([deleteFileMode, filePath = std::get<FileParams>(mParams).filePath] {
            try {
                if (deleteFileMode == Rpc::DeleteFileMode::MoveToTrash) {
                    moveFileToTrashOrDelete(filePath);
                } else {
                    deleteFile(filePath);
                }
            } catch (const QFileError& e) {
                warning().logWithException(e, "Failed to delete torrent file");
            }
        });
    }

    void AddTorrentDialog::AddTorrentParametersWidgets::reset(Rpc* rpc) const {
        const auto initialParameters = getInitialAddTorrentParameters(rpc);
        downloadDirectoryWidget->resetPath(initialParameters.downloadDirectory);
        priorityComboBox->setCurrentIndex(
            // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
            indexOfCasted<int>(priorityComboBoxItems, initialParameters.priority).value()

        );
        startTorrentCheckBox->setChecked(initialParameters.startAfterAdding);
        if (deleteTorrentFileGroupBox) {
            deleteTorrentFileGroupBox->setChecked(initialParameters.deleteTorrentFile);
            moveTorrentFileToTrashCheckBox->setChecked(initialParameters.moveTorrentFileToTrash);
        }
        if (contentLayoutComboBox) {
            contentLayoutComboBox->setCurrentIndex(
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                indexOfCasted<int>(contentLayoutComboBoxItems, initialParameters.contentLayout).value()
            );
        }
    }

    void AddTorrentDialog::AddTorrentParametersWidgets::saveToSettings() const {
        downloadDirectoryWidget->saveDirectories();
        auto* const settings = Settings::instance();
        settings->set_lastAddTorrentPriority(priorityFromComboBoxIndex(priorityComboBox->currentIndex()));
        settings->set_lastAddTorrentStartAfterAdding(startTorrentCheckBox->isChecked());
        if (deleteTorrentFileGroupBox) {
            settings->set_lastAddTorrentDeleteTorrentFile(deleteTorrentFileGroupBox->isChecked());
            settings->set_lastAddTorrentMoveTorrentFileToTrash(moveTorrentFileToTrashCheckBox->isChecked());
        }
        if (contentLayoutComboBox) {
            settings->set_lastAddTorrentContentLayout(contentLayout());
        }
    }

    Settings::TorrentContentLayout AddTorrentDialog::AddTorrentParametersWidgets::contentLayout() const {
        if (!contentLayoutComboBox || contentLayoutComboBox->currentIndex() == -1) {
            return Settings::TorrentContentLayout::Original;
        }
        return contentLayoutComboBoxItems.at(static_cast<size_t>(contentLayoutComboBox->currentIndex()));
    }

    void AddTorrentDialog::AddTorrentParametersWidgets::updateContentLayoutVisibility(Rpc* rpc) const {
        if (contentLayoutComboBox) {
            const bool visible = !rpc->isConnected() || rpc->serverSettings()->serverCapabilities().canSetFilePaths();
            contentLayoutComboBox->setVisible(visible);
            contentLayoutLabel->setVisible(visible);
        }
    }
}
