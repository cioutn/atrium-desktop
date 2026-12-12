using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;
using Windows.Foundation;
using Windows.UI;
using Path = Microsoft.UI.Xaml.Shapes.Path;

namespace Atrium.Settings;

// The battery symbol as the core draws it (native/core/render/battery_glyph.h): a plump rounded body in a
// firm half-strong outline, a small round terminal, the charge solid inside, a bolt cut out of it while
// charging. Width w, height w / Aspect, its top left where it is placed.
internal sealed partial class BatteryGlyph : Canvas
{
    public const double Aspect = 1.8;
    private readonly Path _body = new() { IsHitTestVisible = false }, _nub = new() { IsHitTestVisible = false }, _fill = new() { IsHitTestVisible = false };
    private readonly SolidColorBrush _outline = new(), _ink = new();

    public BatteryGlyph()
    {
        IsHitTestVisible = false;
        _body.Stroke = _nub.Fill = _outline;
        _fill.Fill = _ink;
        Children.Add(_body);
        Children.Add(_nub);
        Children.Add(_fill);
    }

    public void Update(double w, Color ink, int percent, bool charging)
    {
        double gap = w * 0.025, nubW = w * 0.06, bodyW = w - gap - nubW, bodyH = w / Aspect, cy = bodyH / 2;
        double rad = bodyH * 0.3, line = Math.Max(0.75, bodyH * 0.12);
        Width = w;
        Height = bodyH;
        var body = new Rect(line / 2, line / 2, bodyW - line, bodyH - line);
        _outline.Color = StatusGlyph.Fade(ink, 0.55);
        _ink.Color = ink;
        _body.Data = StatusIcons.RoundRect(body, rad);
        _body.StrokeThickness = line;
        _nub.Data = StatusIcons.RoundRect(new Rect(bodyW + gap, cy - bodyH * 0.18, nubW, bodyH * 0.36), nubW);
        double pad = line / 2 + Math.Max(0.75, bodyH * 0.1), level = Math.Clamp(percent / 100.0, 0, 1);
        var inner = new Rect(body.Left + pad, body.Top + pad, Math.Max(0, body.Width - 2 * pad), Math.Max(0, body.Height - 2 * pad));
        var shape = new GeometryGroup { FillRule = FillRule.EvenOdd };
        if (level > 0) shape.Children.Add(StatusIcons.RoundRect(new Rect(inner.Left, inner.Top, inner.Width * level, inner.Height), Math.Max(0, rad - pad)));
        if (charging)
        {
            double bx = (body.Left + body.Right) / 2, k = bodyH * 0.78;
            var bolt = new PathFigure { IsClosed = true, IsFilled = true, StartPoint = Bolt(0) };
            for (int i = 1; i < StatusGlyph.BatteryBoltPoints.Length; i++) bolt.Segments.Add(new LineSegment { Point = Bolt(i) });
            shape.Children.Add(new PathGeometry { Figures = { bolt } });
            Point Bolt(int i) => new(bx + StatusGlyph.BatteryBoltPoints[i].X * k, cy + StatusGlyph.BatteryBoltPoints[i].Y * k);
        }
        _fill.Data = shape;
    }
}

// The control centre's symbol as the menu bar draws it (MenuBar::PaintEntry): two switches, light
// outlines, the upper's knob at its left and the lower's at its right; `size` wide.
internal sealed partial class ControlGlyph : Canvas
{
    public ControlGlyph(double size, Color ink)
    {
        IsHitTestVisible = false;
        double k = size / 15, h = 5.1 * k, r = 2.55 * k, knob = 1.2 * k;
        Width = size;
        Height = 12 * k;
        var brush = new SolidColorBrush(ink);
        foreach (double top in new[] { 0.0, Height - h })
        {
            var pill = new Rectangle { Width = size, Height = h, RadiusX = r, RadiusY = r, Stroke = brush, StrokeThickness = 1.05 * k };
            SetTop(pill, top);
            Children.Add(pill);
            var dot = new Ellipse { Width = 2 * knob, Height = 2 * knob, Fill = brush };
            SetLeft(dot, top == 0 ? 3 * k - knob : size - 3 * k - knob);
            SetTop(dot, top + h / 2 - knob);
            Children.Add(dot);
        }
    }
}
