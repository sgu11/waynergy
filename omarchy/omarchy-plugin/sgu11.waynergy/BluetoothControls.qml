import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import Quickshell.Io
import qs.Commons as Commons
import qs.Ui as Ui

ColumnLayout {
  id: root

  property bool panelOpen: false
  property bool locked: false
  property bool hasCursor: false
  property string currentHost: ""
  property color foreground: Commons.Color.foreground
  property string fontFamily: Commons.Style.font.family
  property var devices: []
  property string pin: ""
  property string localName: ""
  property string requestName: ""
  property string messageKey: ""
  property string messageName: ""
  property bool replied: false
  readonly property bool busy: pairing.running || transport.running
  signal transportChanged()

  spacing: Commons.Style.space(6)

  Commons.Translations { id: strings; directory: Qt.resolvedUrl("i18n") }

  function focusConnect() {
    if (root.requestName) approve.forceActiveFocus()
    else if (root.currentHost) network.forceActiveFocus()
    else if (root.devices.length) hosts.forceActiveFocus()
    else pairButton.forceActiveFocus()
  }

  function refresh() {
    if (!discovery.running) discovery.running = true
  }

  function message(event) {
    let value
    try { value = JSON.parse(event) } catch (_) { return }
    if (value.event === "devices") {
      const previous = hosts.currentValue
      root.devices = value.devices
      const selected = root.devices.findIndex(item => item.id === previous)
      hosts.currentIndex = selected
    } else if (value.event === "ready") {
      root.localName = value.name
      root.pin = value.pin
      root.replied = false
    } else if (value.event === "request") {
      root.requestName = value.name
    } else if (value.event === "error") {
      root.messageKey = "bt.error." + value.reason
      root.replied = true
    } else {
      root.messageKey = "bt." + value.event
      root.messageName = value.name || ""
      root.replied = true
      if (value.event === "paired") root.refresh()
      if (value.event === "connected" || value.event === "network") root.transportChanged()
    }
  }

  function beginPairing() {
    if (root.busy || root.locked) return
    root.messageKey = ""
    root.replied = false
    pairing.running = true
  }

  function changeTransport(command) {
    if (root.busy || root.locked) return
    root.replied = false
    root.messageKey = "bt.working"
    transport.command = ["waynergy-bluetooth"].concat(command)
    transport.running = true
  }

  onPanelOpenChanged: {
    if (panelOpen) refresh()
    else if (pairing.running) pairing.write("cancel\n")
  }

  Process {
    id: discovery
    command: ["waynergy-bluetooth", "list"]
    stdout: SplitParser { onRead: function(line) { root.message(line) } }
  }

  Process {
    id: pairing
    command: ["waynergy-bluetooth", "pair"]
    stdinEnabled: true
    stdout: SplitParser { onRead: function(line) { root.message(line) } }
    onRunningChanged: if (!running) {
      if (!root.pin && !root.replied) root.messageKey = "bt.error.helperUnavailable"
      root.pin = ""
      root.requestName = ""
    }
  }

  Process {
    id: transport
    stdout: SplitParser { onRead: function(line) { root.message(line) } }
    onRunningChanged: if (!running) Qt.callLater(function() {
      if (!transport.running && !root.replied) root.messageKey = "bt.error.operationFailed"
      root.transportChanged()
    })
  }

  Ui.PanelSectionHeader {
    text: strings.t("bt.title")
    foreground: root.foreground
    fontFamily: root.fontFamily
  }

  RowLayout {
    Layout.fillWidth: true
    spacing: Commons.Style.space(6)

    Controls.ComboBox {
      id: hosts
      Layout.fillWidth: true
      enabled: root.devices.length > 0 && !root.busy && !root.currentHost
      model: root.devices
      textRole: "name"
      valueRole: "id"
      currentIndex: -1
      displayText: root.currentHost || (currentIndex < 0 ? strings.t("bt.select") : currentText)
      font.family: root.fontFamily
      font.pixelSize: Commons.Style.font.body
      palette.base: Commons.Color.background
      palette.button: Commons.Color.background
      palette.window: Commons.Color.background
      palette.text: root.foreground
      palette.buttonText: root.foreground
      palette.windowText: root.foreground
    }

    Ui.Button {
      id: connectButton
      visible: !root.currentHost
      text: strings.t("bt.connect")
      enabled: hosts.currentIndex >= 0 && !root.busy && !root.locked
      focusable: true
      bordered: true
      foreground: root.foreground
      onClicked: root.changeTransport(["connect", hosts.currentValue])
    }

    Ui.Button {
      id: network
      visible: !!root.currentHost
      text: strings.t("bt.useNetwork")
      enabled: !root.busy && !root.locked
      focusable: true
      bordered: true
      foreground: root.foreground
      onClicked: root.changeTransport(["network"])
    }
  }

  Ui.Button {
    id: pairButton
    text: pairing.running ? strings.t("bt.cancel") : strings.t("bt.pair")
    enabled: !transport.running && !root.locked
    hasCursor: root.hasCursor
    focusable: true
    bordered: true
    foreground: root.foreground
    onClicked: if (pairing.running) pairing.write("cancel\n"); else root.beginPairing()
  }

  Text {
    Layout.fillWidth: true
    visible: root.pin !== ""
    text: strings.t("bt.pin").arg(root.localName).arg(root.pin)
    textFormat: Text.PlainText
    wrapMode: Text.WordWrap
    color: root.foreground
    font.family: root.fontFamily
    font.pixelSize: Commons.Style.font.body
  }

  RowLayout {
    visible: root.requestName !== ""
    Layout.fillWidth: true
    spacing: Commons.Style.space(5)

    Text {
      Layout.fillWidth: true
      text: strings.t("bt.confirm").arg(root.requestName)
      textFormat: Text.PlainText
      wrapMode: Text.WordWrap
      color: root.foreground
      font.family: root.fontFamily
      font.pixelSize: Commons.Style.font.body
    }
    Ui.Button {
      id: approve
      text: strings.t("bt.approve")
      focusable: true
      bordered: true
      onClicked: {
        root.requestName = ""
        pairing.write("accept\n")
      }
    }
    Ui.Button {
      text: strings.t("bt.reject")
      focusable: true
      onClicked: pairing.write("reject\n")
    }
  }

  Text {
    Layout.fillWidth: true
    visible: root.messageKey !== ""
    text: visible ? strings.t(root.messageKey).arg(root.messageName) : ""
    textFormat: Text.PlainText
    wrapMode: Text.WordWrap
    color: root.foreground
    font.family: root.fontFamily
    font.pixelSize: Commons.Style.font.body
  }
}
