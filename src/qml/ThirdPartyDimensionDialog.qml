pragma ComponentBehavior: Bound

import BedrockMap 1.0
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "controls"

/// Import a whole dimension from another world as an international Bedrock
/// Edition custom dimension, using one universal behavior pack per world.
AppDialog {
    id: root

    property var controller: null
    property string teleportCommand: ""
    property var clipboardInfo: ({})
    property url selectedFileUrl: ""
    property string selectedFileName: ""

    signal chooseFileRequested

    title: qsTr("Add third-party dimension")
    preferredWidth: Theme.ui(460)
    clip: true

    component SectionLabel: Text {
        color: Theme.muted
        font.pixelSize: Theme.fontSmall
        wrapMode: Text.Wrap
    }

    function refreshClipboardInfo() {
        clipboardInfo = root.controller ? root.controller.clipboardDimensionInfo() : ({})
    }

    function openDialog() {
        sourceSwitch.currentIndex = 0
        nameField.text = ""
        identifierField.text = ""
        offsetXField.text = "0"
        offsetZField.text = "0"
        teleportCommand = ""
        selectedFileUrl = ""
        selectedFileName = ""
        refreshClipboardInfo()
        open()
    }

    function setSelectedFile(url) {
        selectedFileUrl = url
        const path = url.toString()
        selectedFileName = decodeURIComponent(path.substring(path.lastIndexOf("/") + 1))
    }

    Connections {
        target: root.controller
        function onDimensionRegistered(identifier, dimensionId, command) {
            root.teleportCommand = command
            App.notifications.info(qsTr("Dimension %1 registered (ID %2).").arg(identifier).arg(dimensionId))
        }
    }

    contentItem: ColumnLayout {
        spacing: Theme.gapMedium

        ScrollView {
            id: contentScroll
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 0
            Layout.preferredHeight: contentColumn.implicitHeight
            contentWidth: availableWidth
            contentHeight: contentColumn.implicitHeight
            clip: true
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            ScrollBar.vertical: AppScrollBar {}

            ColumnLayout {
                id: contentColumn
                width: contentScroll.availableWidth
                spacing: Theme.gapMedium

                SectionLabel {
                    text: qsTr("Source")
                }

                AppSegmentedControl {
                    id: sourceSwitch
                    Layout.fillWidth: true
                    options: [qsTr("Clipboard"), qsTr("File")]
                    onActivated: index => {
                        if (index === 0)
                            root.refreshClipboardInfo()
                    }
                }

                Rectangle {
                    Layout.fillWidth: true
                    visible: sourceSwitch.currentIndex === 0
                    radius: Theme.radiusMedium
                    color: Theme.surfaceAlt
                    implicitHeight: clipboardColumn.implicitHeight + Theme.gapMedium * 2

                    ColumnLayout {
                        id: clipboardColumn
                        anchors.fill: parent
                        anchors.margins: Theme.gapMedium
                        spacing: Theme.gapTiny

                        Text {
                            Layout.fillWidth: true
                            text: root.clipboardInfo.sourceWorldName
                                  ? qsTr("Copied from: %1 / %2").arg(root.clipboardInfo.sourceWorldName || "")
                                    .arg(root.clipboardInfo.sourceDimensionName || "")
                                  : qsTr("No dimension bundle in clipboard. Export a dimension first.")
                            color: root.clipboardInfo.sourceWorldName ? Theme.text : Theme.muted
                            font.pixelSize: Theme.fontMedium
                            wrapMode: Text.Wrap
                        }
                        Text {
                            Layout.fillWidth: true
                            visible: !!root.clipboardInfo.sourceWorldName
                            text: qsTr("Chunk range: %1..%2 , %3..%4").arg(root.clipboardInfo.minChunkX)
                                .arg(root.clipboardInfo.maxChunkX).arg(root.clipboardInfo.minChunkZ)
                                .arg(root.clipboardInfo.maxChunkZ)
                            color: Theme.muted
                            font.pixelSize: Theme.fontSmall
                            wrapMode: Text.Wrap
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    visible: sourceSwitch.currentIndex === 1
                    spacing: Theme.gapSmall

                    Text {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.selectedFileName.length > 0 ? root.selectedFileName : qsTr("No file selected")
                        color: root.selectedFileName.length > 0 ? Theme.text : Theme.muted
                        font.pixelSize: Theme.fontMedium
                        elide: Text.ElideMiddle
                    }
                    AppButton {
                        text: qsTr("Choose file")
                        compact: true
                        onClicked: root.chooseFileRequested()
                    }
                }

                SectionLabel {
                    text: qsTr("Dimension details")
                }

                AppTextField {
                    id: nameField
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    placeholderText: qsTr("Display name (optional)")
                }

                AppTextField {
                    id: identifierField
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    placeholderText: qsTr("Identifier (optional, e.g. bedrockmap:a_overworld)")
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.gapSmall

                    AppTextField {
                        id: offsetXField
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        placeholderText: qsTr("Offset X (chunks)")
                        validator: IntValidator {}
                    }
                    AppTextField {
                        id: offsetZField
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        placeholderText: qsTr("Offset Z (chunks)")
                        validator: IntValidator {}
                    }
                }

                Text {
                    Layout.fillWidth: true
                    text: qsTr("One universal behavior pack will be installed in this world. Every added dimension writes a declaration into it; no reinstall needed. Requires Minecraft 1.26.50 or newer.")
                    color: Theme.muted
                    font.pixelSize: Theme.fontSmall
                    wrapMode: Text.Wrap
                }

                Rectangle {
                    Layout.fillWidth: true
                    visible: root.teleportCommand.length > 0
                    radius: Theme.radiusMedium
                    color: Theme.surfaceAlt
                    implicitHeight: commandColumn.implicitHeight + Theme.gapMedium * 2

                    ColumnLayout {
                        id: commandColumn
                        anchors.fill: parent
                        anchors.margins: Theme.gapMedium
                        spacing: Theme.gapTiny

                        Text {
                            Layout.fillWidth: true
                            text: qsTr("Enter in Minecraft:")
                            color: Theme.muted
                            font.pixelSize: Theme.fontSmall
                            wrapMode: Text.Wrap
                        }
                        AppTextArea {
                            Layout.fillWidth: true
                            readOnly: true
                            selectByMouse: !Theme.touch
                            text: root.teleportCommand
                            color: Theme.text
                            font.pixelSize: Theme.fontMedium
                            wrapMode: TextEdit.WrapAnywhere
                            background: null
                            implicitHeight: Math.max(Theme.ui(48), contentHeight + topPadding + bottomPadding)
                        }
                        AppButton {
                            Layout.alignment: Qt.AlignLeft
                            text: qsTr("Copy command")
                            onClicked: {
                                if (root.controller)
                                    root.controller.copyText(root.teleportCommand)
                                App.notifications.info(qsTr("Command copied."))
                            }
                        }
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.gapSmall

            Item {
                Layout.fillWidth: true
            }

            AppButton {
                text: qsTr("Cancel")
                onClicked: root.close()
            }
            AppButton {
                text: qsTr("Add")
                primary: true
                enabled: !!root.controller && (sourceSwitch.currentIndex === 0 || root.selectedFileUrl.toString().length > 0)
                onClicked: {
                    const dx = parseInt(offsetXField.text, 10) || 0
                    const dz = parseInt(offsetZField.text, 10) || 0
                    if (sourceSwitch.currentIndex === 0) {
                        if (!root.clipboardInfo.sourceWorldName) {
                            App.notifications.info(qsTr("No dimension bundle in clipboard."))
                            return
                        }
                        if (root.controller.addDimensionFromClipboardAsync(nameField.text, identifierField.text, dx, dz))
                            root.close()
                    } else if (root.controller.addDimensionFromFileAsync(root.selectedFileUrl, nameField.text,
                                                                          identifierField.text, dx, dz)) {
                        root.close()
                    }
                }
            }
        }
    }
}
