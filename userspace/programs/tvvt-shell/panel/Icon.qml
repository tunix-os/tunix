// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import QtQuick.Shapes

// Original 24-unit line art. No private-use glyphs, icon font, texture atlas
// assumptions or theme-daemon requests. Both Qt renderers consume the paths.
Shape {
    id: icon
    required property string name
    property color ink: Style.ink
    property int size: 17
    width: 24
    height: 24
    scale: size / 24
    // Use edge coverage on GL without multisampling the entire panel.
    preferredRendererType: Shape.CurveRenderer
    antialiasing: true
    ShapePath {
        strokeColor: icon.ink
        strokeWidth: 1.85
        fillColor: "transparent"
        capStyle: ShapePath.RoundCap
        joinStyle: ShapePath.RoundJoin
        PathSvg {
            path: {
                switch (icon.name) {
                case "mark": return "M3 5H21L18 9H14V17L10 21V9H6ZM4 13H7M17 13H20";
                case "grid": return "M3 3H10V10H3ZM14 3H21V10H14ZM3 14H10V21H3ZM14 14H21V21H14Z";
                case "terminal": return "M3 4H21V20H3ZM7 9L10 12L7 15M13 15H17";
                case "window": return "M3 5H21V19H3ZM3 9H21";
                case "work": return "M3 5H21V19H3ZM11 5V19M11 12H21";
                case "bell": return "M4 17H20L18 14V10A6 6 0 0 0 6 10V14ZM10 20Q12 22 14 20M12 2V4";
                case "play": return "M6 4L19 12L6 20Z";
                case "pause": return "M8 5V19M16 5V19";
                case "next": return "M5 5L16 12L5 19ZM19 5V19";
                case "previous": return "M19 5L8 12L19 19ZM5 5V19";
                case "time": return "M21 12A9 9 0 1 1 3 12A9 9 0 1 1 21 12M12 7V12L16 14";
                case "cpu": return "M5 5H19V19H5ZM9 9H15V15H9ZM9 2V5M15 2V5M9 19V22M15 19V22M2 9H5M2 15H5M19 9H22M19 15H22";
                case "memory": return "M2 6H22V16H2ZM5 16V19M9 16V19M15 16V19M19 16V19M6 10V12M10 10V12M14 10V12M18 10V12";
                case "speaker": return "M3 9H7L13 4V20L7 15H3ZM16 9Q20 12 16 15M19 6Q25 12 19 18";
                case "muted": return "M3 9H7L13 4V20L7 15H3ZM16 9L22 15M16 15L22 9";
                case "microphone": return "M9 5A3 3 0 0 1 15 5V12A3 3 0 0 1 9 12ZM5 10V12A7 7 0 0 0 19 12V10M12 19V22M9 22H15";
                case "disk": return "M2 13L5 5H19L22 13V19H2ZM2 13H22M6 16H7M10 16H11";
                case "network": return "M8 2H16V9H8ZM2 16H9V22H2ZM15 16H22V22H15ZM12 9V12M5.5 16V12H18.5V16";
                case "offline": return "M3 4L20 21M8 3H16V9H14M2 16H9V22H2ZM5 16V12H9M17 12H19V14";
                case "sliders": return "M3 7H7M13 7H21M10 4A3 3 0 1 0 10 10A3 3 0 1 0 10 4M3 17H12M18 17H21M15 14A3 3 0 1 0 15 20A3 3 0 1 0 15 14";
                case "lock": return "M5 10H19V21H5ZM8 10V7A4 4 0 0 1 16 7V10M12 14V17";
                case "logout": return "M11 4H4V20H11M10 12H22M17 7L22 12L17 17";
                case "pin": return "M14 3L21 10L18 11L14 15L15 19L5 9L9 10L13 6ZM10 14L4 20";
                case "search": return "M17 10A7 7 0 1 1 3 10A7 7 0 1 1 17 10M15 15L21 21";
                case "sharing": return "M3 4H21V16H3ZM8 20H16M12 16V20M9 10L11 12L15 8";
                case "palette": return "M21 11Q21 3 12 3A9 9 0 0 0 12 21Q15 21 14 18Q12 14 17 14Q21 14 21 11M7 10V10.5M11 7V7.5M16 8V8.5";
                case "files": return "M3 5H10L13 8H21V19H3ZM3 10H21";
                case "note": return "M4 3H20V14L14 21H4ZM14 21V14H20M8 8H16M8 12H11";
                case "space": return "M3 5V19M21 5V19M6 12H18M9 9L6 12L9 15M15 9L18 12L15 15";
                case "divider": return "M8 12H4M12 3V21M16 12H20";
                case "missing": return "M12 3L22 20H2ZM12 10V14M12 17V17.1";
                case "edit": return "M4 16L16 4L20 8L8 20H4ZM13 7L17 11M13 20H21";
                case "add": return "M4 12H20M12 4V20";
                case "undo": return "M8 5L3 10L8 15M4 10H14Q21 10 21 19";
                case "redo": return "M16 5L21 10L16 15M20 10H10Q3 10 3 19";
                case "resize": return "M7 20L20 7M14 20L20 14";
                case "check": return "M3 13L9 19L21 5";
                case "more": return "M8 5L15 12L8 19";
                case "back": return "M16 5L9 12L16 19";
                case "move": return "M3 12H21M12 3V21M6 9L3 12L6 15M18 9L21 12L18 15M9 6L12 3L15 6M9 18L12 21L15 18";
                case "trash": return "M3 6H21M6 6L7 21H17L18 6M9 6V3H15V6M10 10V17M14 10V17";
                case "copy": return "M8 8H20V21H8ZM4 16V3H16";
                case "panel": return "M3 4H21V20H3ZM3 10H21M7 7H9M12 7H16";
                case "close": return "M6 6L18 18M6 18L18 6";
                default: return "";
                }
            }
        }
    }
}
