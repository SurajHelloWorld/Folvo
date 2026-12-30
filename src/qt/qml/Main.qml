import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import Folvo 1.0

ApplicationWindow {
    id: win
    width: 1240
    height: 840
    visible: true
    title: pdf.hasDocument ? (pdf.fileName + " — Folvo") : "Folvo"
    color: pdf.darkMode ? "#12151a" : "#1f242d"

    property bool sidebarOpen: false
    property bool findOpen: false

    FileDialog {
        id: openDlg
        title: "Open PDF"
        nameFilters: ["PDF files (*.pdf)", "All files (*)"]
        onAccepted: pdf.openFile(selectedFile)
    }

    header: ToolBar {
        background: Rectangle { color: pdf.darkMode ? "#161a21" : "#252b36" }
        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 8
            anchors.rightMargin: 8
            spacing: 6

            ToolButton {
                text: "☰"
                font.pixelSize: 15
                checked: win.sidebarOpen
                onClicked: win.sidebarOpen = !win.sidebarOpen
                ToolTip.visible: hovered
                ToolTip.text: "Sidebar (Tab)"
            }
            ToolButton {
                text: "Open"
                onClicked: openDlg.open()
            }
            ToolButton {
                text: "Save"
                enabled: pdf.hasDocument
                onClicked: pdf.saveIncremental()
            }

            Rectangle { width: 1; height: 20; color: "#3a4354"; opacity: 0.7 }

            ToolButton { text: "↑"; enabled: pdf.hasDocument; onClicked: pdf.prevPage() }
            TextField {
                id: pageField
                implicitWidth: 52
                horizontalAlignment: Text.AlignHCenter
                text: pdf.hasDocument ? (pdf.currentPage + 1).toString() : "0"
                onAccepted: {
                    let p = parseInt(text)
                    if (!isNaN(p) && p >= 1) pdf.goToPage(p - 1)
                }
            }
            Label {
                text: "/ " + pdf.pageCount
                color: "#c8d2e3"
            }
            ToolButton { text: "↓"; enabled: pdf.hasDocument; onClicked: pdf.nextPage() }

            Item { Layout.fillWidth: true }

            Label {
                text: pdf.fileName
                elide: Text.ElideMiddle
                Layout.maximumWidth: 260
                color: "#dbe4f2"
                font.weight: Font.Medium
            }

            Item { Layout.fillWidth: true }

            ToolButton { text: "−"; onClicked: pdf.zoomOut() }
            Label {
                text: Math.round(pdf.zoom * 100) + "%"
                color: "#dbe4f2"
                Layout.preferredWidth: 48
                horizontalAlignment: Text.AlignHCenter
            }
            ToolButton { text: "+"; onClicked: pdf.zoomIn() }
            ToolButton { text: "Fit W"; onClicked: pdf.fitWidth() }
            ToolButton { text: "Fit P"; onClicked: pdf.fitPage() }
            ToolButton { text: "↻"; onClicked: pdf.rotateCW(); ToolTip.visible: hovered; ToolTip.text: "Rotate CW (r)" }
            ToolButton {
                text: pdf.darkMode ? "☀" : "☾"
                checked: pdf.darkMode
                onClicked: pdf.darkMode = !pdf.darkMode
                ToolTip.visible: hovered
                ToolTip.text: "Dark Mode (i)"
            }
            ToolButton {
                text: "Find"
                checked: win.findOpen
                onClicked: {
                    win.findOpen = !win.findOpen
                    if (win.findOpen) findField.forceActiveFocus()
                }
            }
            ToolButton {
                text: "OCR"
                enabled: pdf.hasDocument
                onClicked: pdf.ocrCurrentPage()
                ToolTip.visible: hovered
                ToolTip.text: "Offline Tesseract OCR current page → Clipboard"
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Collapsible Find bar
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 42
            visible: win.findOpen
            color: pdf.darkMode ? "#1a1f28" : "#2b323f"
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 10
                anchors.rightMargin: 10
                spacing: 6
                TextField {
                    id: findField
                    Layout.fillWidth: true
                    placeholderText: "Find in document…"
                    onAccepted: pdf.runSearch(text, false)
                }
                ToolButton { text: "Prev"; onClicked: pdf.runSearch(findField.text, true) }
                ToolButton { text: "Next"; onClicked: pdf.runSearch(findField.text, false) }
                Label { text: pdf.searchStatus; color: "#c8d2e3" }
                ToolButton { text: "✕"; onClicked: { win.findOpen = false; pdf.clearSearch() } }
            }
        }

        // Main Split: Sidebar + GPU PDF Viewport
        SplitView {
            Layout.fillWidth: true
            Layout.fillHeight: true

            Rectangle {
                visible: win.sidebarOpen
                SplitView.preferredWidth: 250
                SplitView.minimumWidth: 180
                color: pdf.darkMode ? "#161a21" : "#232934"

                ColumnLayout {
                    anchors.fill: parent
                    spacing: 0

                    TabBar {
                        id: sideTabs
                        Layout.fillWidth: true
                        TabButton { text: "Outline" }
                        TabButton { text: "Layers" }
                        TabButton { text: "Notes" }
                    }

                    StackLayout {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        currentIndex: sideTabs.currentIndex

                        // Outline tab
                        ListView {
                            clip: true
                            model: pdf.outlineModel
                            delegate: ItemDelegate {
                                width: ListView.view.width
                                text: "  ".repeat(modelData.depth) + modelData.title
                                onClicked: if (modelData.page >= 0) pdf.goToPage(modelData.page)
                            }
                        }

                        // Live OCG Layers tab
                        ListView {
                            clip: true
                            model: pdf.layerModel
                            delegate: CheckDelegate {
                                width: ListView.view.width
                                text: modelData.name
                                checked: modelData.enabled
                                onToggled: pdf.toggleLayer(modelData.id, checked)
                            }
                        }

                        // Annotations tab
                        ListView {
                            clip: true
                            model: pdf.annotModel
                            delegate: RowLayout {
                                width: ListView.view.width
                                Label {
                                    Layout.fillWidth: true
                                    leftPadding: 8
                                    text: modelData.contents
                                    elide: Text.ElideRight
                                    color: "#dbe4f2"
                                }
                                ToolButton {
                                    text: "🗑"
                                    onClicked: pdf.deleteAnnot(modelData.index)
                                }
                            }
                        }
                    }
                }
            }

            // GPU-accelerated Folvo Core viewport
            FolvoPdfView {
                id: pdf
                SplitView.fillWidth: true
                SplitView.fillHeight: true

                Label {
                    anchors.centerIn: parent
                    visible: !pdf.hasDocument
                    text: "Open a PDF (Ctrl+O) to test Folvo Core (Qt 6 GPU Scene Graph)"
                    color: "#9aa7be"
                    font.pixelSize: 15
                }
            }
        }
    }

    footer: Rectangle {
        implicitHeight: 26
        color: pdf.darkMode ? "#13171e" : "#1f2530"
        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            Label {
                text: pdf.statusText
                color: "#b7c4d9"
                font.pixelSize: 12
                Layout.fillWidth: true
                elide: Text.ElideRight
            }
            Label {
                visible: pdf.showPerf
                text: pdf.perfText
                color: "#7dd3fc"
                font.family: "monospace"
                font.pixelSize: 11
            }
        }
    }

    // Keyboard shortcuts
    Shortcut { sequence: "Ctrl+O"; onActivated: openDlg.open() }
    Shortcut { sequence: "Ctrl+S"; onActivated: pdf.saveIncremental() }
    Shortcut { sequence: "Ctrl+F"; onActivated: { win.findOpen = true; findField.forceActiveFocus() } }
    Shortcut { sequence: "Escape"; onActivated: { win.findOpen = false; pdf.clearSearch() } }
    Shortcut { sequence: "Tab"; onActivated: win.sidebarOpen = !win.sidebarOpen }
    Shortcut { sequence: "i"; onActivated: pdf.darkMode = !pdf.darkMode }
    Shortcut { sequence: "r"; onActivated: pdf.rotateCW() }
    Shortcut { sequence: "Shift+R"; onActivated: pdf.rotateCCW() }
    Shortcut { sequence: "w"; onActivated: pdf.fitWidth() }
    Shortcut { sequence: "p"; onActivated: pdf.fitPage() }
    Shortcut { sequence: "+"; onActivated: pdf.zoomIn() }
    Shortcut { sequence: "="; onActivated: pdf.zoomIn() }
    Shortcut { sequence: "-"; onActivated: pdf.zoomOut() }
    Shortcut { sequence: "j"; onActivated: pdf.panBy(0, 80) }
    Shortcut { sequence: "k"; onActivated: pdf.panBy(0, -80) }
    Shortcut { sequence: "Space"; onActivated: pdf.panBy(0, pdf.height * 0.85) }
    Shortcut { sequence: "g"; onActivated: pdf.goToPage(0) }
    Shortcut { sequence: "Shift+G"; onActivated: pdf.goToPage(pdf.pageCount - 1) }
    Shortcut { sequence: "F12"; onActivated: pdf.showPerf = !pdf.showPerf }

    Component.onCompleted: {
        if (startupFile.length > 0) {
            pdf.openFile(startupFile)
        }
        if (startupPerf) {
            pdf.showPerf = true
        }
    }
}
