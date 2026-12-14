import QtQuick

Text {
    required property real centerX
    x: Math.max(0, Math.min(centerX - width / 2, parent.width - width))
    visible: text.length > 0
    z: 1
    color: text.startsWith("红方") ? "#FFB0A8" : "#ABD9FF"
    style: Text.Outline
    styleColor: "#20242A"
    font.pixelSize: 8
}
