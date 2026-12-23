import QtQuick 2.15

Text {
    property string backend: ""
    property real decodeFps: 0
    property real paintFps: 0

    text: backend + "   解码 " + decodeFps.toFixed(1) + "   绘制 " + paintFps.toFixed(1) + " FPS"
    color: paintFps >= 55 ? "#80ffb0" : (paintFps >= 30 ? "#ffd36a" : "#ff8080")
    font.pixelSize: 13
    font.bold: true
    style: Text.Outline
    styleColor: "#000000"
}
