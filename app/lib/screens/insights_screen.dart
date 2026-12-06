import 'dart:math' as math;

import 'package:flutter/cupertino.dart';

import '../model.dart';
import '../theme.dart';
import '../widgets.dart';

/// The Isolation Forest, made visible.
///
/// This is the only objective with no physical presence: there is no light for
/// it on the panel and no sound it makes. Without a screen it exists solely in
/// a log file, which is a poor way to defend a thesis objective.
///
/// EVERYTHING HERE IS THE PANEL'S OWN. The scores, the usual values, the lines
/// and the verdict words all come from the panel's status ([ModelInfo]); the
/// app draws them and decides nothing. An hour the panel has not scored is a
/// hollow dot, never a zero. In demo mode the same screen shows the demo's
/// virtual day instead, and says so at the top.
class InsightsScreen extends StatelessWidget {
  const InsightsScreen({super.key, required this.state});

  final PanelState state;

  @override
  Widget build(BuildContext context) {
    final m = state.model;
    final last = m.shownLast;
    return SafeArea(
      bottom: false,
      child: ListView(
        padding: lsPagePadding(context),
        children: [
          LsTitle(title: 'Insights', trailing: _chip(m)),
          const SizedBox(height: LsSizes.gap),
          if (!m.reported) ...[
            _note(LsColors.cautionBg, LsColors.caution, 'Not reported yet',
                'This panel\'s firmware does not report the model. Update it '
                    'to see the hourly scores here.'),
            const SizedBox(height: LsSizes.gap),
          ],
          if (m.demoOn) ...[
            _note(LsColors.cautionBg, LsColors.caution,
                'Demo mode - virtual ${_hm(m.demoHour, m.demoMinute)}',
                'One hour lasts ${m.demoHourSeconds ~/ 60} minutes. Each is '
                    'compared with a normal hour squeezed the same way. '
                    'Nothing is learned while the demo runs.'),
            const SizedBox(height: LsSizes.gap),
          ],
          if (m.warningActive) ...[
            _note(LsColors.askingBg, LsColors.asking,
                m.warningDemo ? 'Unusual routine (demo)' : 'Unusual routine',
                'Up to ${_hm(m.warningHour, 0)}: ${m.warningReason}. The family '
                    'has been told by Telegram and SMS. Not an emergency.'),
            const SizedBox(height: LsSizes.gap),
          ],
          _gaugeCard(m, last),
          const SizedBox(height: LsSizes.gap),
          if (last != null) ...[
            _againstUsualCard(last),
            const SizedBox(height: LsSizes.gap),
          ],
          _dayCard(m),
          const SizedBox(height: LsSizes.gap),
          _howCard(),
          const SizedBox(height: LsSizes.gap),
          _learningCard(m),
        ],
      ),
    );
  }

  static String _hm(int h, int min) =>
      '${h.clamp(0, 23).toString().padLeft(2, '0')}:${min.toString().padLeft(2, '0')}';

  static Color _colour(String verdict) => switch (verdict) {
        'critical' => LsColors.alarm,
        'warning' => LsColors.asking,
        'notice' => const Color(0xFFE0B100),
        _ => LsColors.calm,
      };

  static String _word(String verdict) => switch (verdict) {
        'critical' => 'Very unusual',
        'warning' => 'Unusual',
        'notice' => 'A little unusual',
        _ => 'Usual',
      };

  Widget _chip(ModelInfo m) {
    final (label, fg, bg) = m.demoOn
        ? ('DEMO', LsColors.caution, LsColors.cautionBg)
        : m.warmingUp
            ? ('LEARNING ${m.learnedDays}/${m.warmupDays}', LsColors.secondary,
                LsColors.chipNeutral)
            : m.fromPanel
                ? ('LEARNED', LsColors.calmText, LsColors.calmBg)
                : ('PC MODEL', LsColors.secondary, LsColors.chipNeutral);
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 5),
      decoration:
          BoxDecoration(color: bg, borderRadius: BorderRadius.circular(999)),
      child: Text(label,
          style: TextStyle(fontSize: 11, fontWeight: FontWeight.w700, color: fg)),
    );
  }

  Widget _note(Color bg, Color fg, String title, String body) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 16, vertical: 14),
      decoration: BoxDecoration(
          color: bg, borderRadius: BorderRadius.circular(LsSizes.rowRadius)),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          Text(title,
              style: TextStyle(
                  fontSize: 13, fontWeight: FontWeight.w700, color: fg)),
          const SizedBox(height: 3),
          Text(body,
              style: TextStyle(fontSize: 12.5, height: 1.45, color: fg)),
        ],
      ),
    );
  }

  Widget _cardTitle(String title, String caption) => Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          Text(title,
              style: const TextStyle(
                  fontSize: 14,
                  fontWeight: FontWeight.w600,
                  color: LsColors.text)),
          const SizedBox(height: 2),
          Text(caption, style: LsType.caption),
        ],
      );

  // ---- 1. the gauge ----------------------------------------------------------

  Widget _gaugeCard(ModelInfo m, ModelHour? last) {
    return LsCard(
      padding: const EdgeInsets.symmetric(horizontal: 18, vertical: 16),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          _cardTitle('The last hour\'s score',
              'How easily the model could single this hour out'),
          const SizedBox(height: 12),
          SizedBox(
            height: 120,
            child: CustomPaint(
              painter: _GaugePainter(last?.score, m.notice, m.warning, m.critical),
              size: Size.infinite,
            ),
          ),
          const SizedBox(height: 4),
          Center(
            child: last == null
                ? const Text('No hour scored yet today', style: LsType.caption)
                : Column(children: [
                    Text(last.score.toStringAsFixed(2),
                        style: TextStyle(
                            fontSize: 26,
                            fontWeight: FontWeight.w700,
                            color: _colour(last.verdict))),
                    Text(
                        '${_hm(last.hour, 0)} - ${_hm((last.hour + 1) % 24, 0)} · '
                        '${_word(last.verdict)}',
                        style: LsType.caption),
                  ]),
          ),
          const SizedBox(height: 10),
          const Text(
              'About 0.5 is an ordinary hour. The further round the dial, the '
              'fewer questions it took to single this hour out.',
              style: LsType.caption),
        ],
      ),
    );
  }

  // ---- 2. this hour against usual --------------------------------------------

  Widget _againstUsualCard(ModelHour h) {
    const names = ['Movement', 'Longest stillness', 'Cooking'];
    const units = [' reports/hour', ' min', ' amp-min'];
    return LsCard(
      padding: const EdgeInsets.symmetric(horizontal: 18, vertical: 16),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          _cardTitle('${_hm(h.hour, 0)} against usual',
              'The three things the model looks at, beside what this hour of '
                  'the day usually shows'),
          const SizedBox(height: 14),
          for (var k = 0; k < 3 && k < h.raw.length && k < h.usual.length; k++) ...[
            _compareRow(names[k], units[k], h.raw[k], h.usual[k],
                k < h.z.length ? h.z[k] : 0),
            if (k < 2) const SizedBox(height: 14),
          ],
        ],
      ),
    );
  }

  Widget _compareRow(String name, String unit, double v, double usual, double z) {
    final top = math.max(math.max(v, usual), 1.0);
    final off = z.abs();
    final (said, colour) = off < 1
        ? ('About as usual', LsColors.calm)
        : off < 3
            ? (z > 0 ? 'Somewhat more than usual' : 'Somewhat less than usual',
                const Color(0xFFE0B100))
            : (z > 0 ? 'Far more than usual' : 'Far less than usual',
                LsColors.asking);
    Widget bar(double x, Color c) => LayoutBuilder(
          builder: (_, box) => Container(
            height: 8,
            width: math.max(3, box.maxWidth * (x / top)),
            decoration: BoxDecoration(
                color: c, borderRadius: BorderRadius.circular(4)),
          ),
        );
    return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      mainAxisSize: MainAxisSize.min,
      children: [
        Row(children: [
          Expanded(
              child: Text(name,
                  style: const TextStyle(
                      fontSize: 13,
                      fontWeight: FontWeight.w600,
                      color: LsColors.text))),
          Text(said,
              style: TextStyle(
                  fontSize: 12, fontWeight: FontWeight.w600, color: colour)),
        ]),
        const SizedBox(height: 6),
        Row(children: [
          const SizedBox(width: 62, child: Text('This hour', style: LsType.caption)),
          Expanded(child: Align(alignment: Alignment.centerLeft, child: bar(v, colour))),
          SizedBox(
              width: 70,
              child: Text('${v.toStringAsFixed(0)}$unit',
                  textAlign: TextAlign.right, style: LsType.caption)),
        ]),
        const SizedBox(height: 4),
        Row(children: [
          const SizedBox(width: 62, child: Text('Usual', style: LsType.caption)),
          Expanded(
              child: Align(
                  alignment: Alignment.centerLeft,
                  child: bar(usual, const Color(0xFFC9CDD3)))),
          SizedBox(
              width: 70,
              child: Text(usual.toStringAsFixed(0),
                  textAlign: TextAlign.right, style: LsType.caption)),
        ]),
      ],
    );
  }

  // ---- 3. the day, hour by hour ----------------------------------------------

  Widget _dayCard(ModelInfo m) {
    final day = m.shownDay;
    final now = m.demoOn ? m.demoHour : m.hourNow;
    return LsCard(
      padding: const EdgeInsets.symmetric(horizontal: 18, vertical: 16),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          _cardTitle(m.demoOn ? 'The demo day, hour by hour' : 'Today, hour by hour',
              'One dot per hour, coloured by how unusual it was'),
          const SizedBox(height: 14),
          SizedBox(
            height: 96,
            child: CustomPaint(
              painter: _DayPainter(day, now, m),
              size: Size.infinite,
            ),
          ),
          const SizedBox(height: 10),
          Wrap(spacing: 12, runSpacing: 6, children: [
            _legend(LsColors.calm, 'Usual'),
            _legend(const Color(0xFFE0B100), 'A little'),
            _legend(LsColors.asking, 'Unusual'),
            _legend(LsColors.alarm, 'Very'),
            _legend(null, 'Not scored'),
          ]),
          const SizedBox(height: 10),
          const Text(
              'One unusual hour is only noted. Two in a row - the bracket - '
              'or one very unusual hour sends the family a warning.',
              style: LsType.caption),
        ],
      ),
    );
  }

  Widget _legend(Color? c, String label) => Row(
        mainAxisSize: MainAxisSize.min,
        children: [
          Container(
            width: 10,
            height: 10,
            decoration: BoxDecoration(
              color: c,
              shape: BoxShape.circle,
              border: c == null
                  ? Border.all(color: LsColors.chevron, width: 1.5)
                  : null,
            ),
          ),
          const SizedBox(width: 5),
          Text(label, style: LsType.caption),
        ],
      );

  // ---- 4. how it decides -----------------------------------------------------

  Widget _howCard() {
    const steps = [
      ('Counts the hour', 'Movement, the longest stillness, and cooking.'),
      ('Compares it with the usual', 'With the same hour of an ordinary day - '
          'Sundays kept apart, because of Mass.'),
      ('Plays twenty questions', '200 random question-trees try to single the '
          'hour out. The fewer questions it takes, the higher the score.'),
      ('Waits for a pattern', 'Two unusual hours in a row, or one very '
          'unusual hour, sends a warning by Telegram and SMS. It is never an '
          'emergency alarm.'),
    ];
    return LsCard(
      padding: const EdgeInsets.symmetric(horizontal: 18, vertical: 16),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          _cardTitle('How it decides', 'An Isolation Forest, on the panel, offline'),
          const SizedBox(height: 12),
          for (var i = 0; i < steps.length; i++) ...[
            Row(crossAxisAlignment: CrossAxisAlignment.start, children: [
              Container(
                width: 22,
                height: 22,
                alignment: Alignment.center,
                decoration: const BoxDecoration(
                    color: LsColors.chipNeutral, shape: BoxShape.circle),
                child: Text('${i + 1}',
                    style: const TextStyle(
                        fontSize: 12,
                        fontWeight: FontWeight.w700,
                        color: LsColors.secondary)),
              ),
              const SizedBox(width: 10),
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    Text(steps[i].$1,
                        style: const TextStyle(
                            fontSize: 13,
                            fontWeight: FontWeight.w600,
                            color: LsColors.text)),
                    const SizedBox(height: 2),
                    Text(steps[i].$2, style: LsType.body),
                  ],
                ),
              ),
            ]),
            if (i < steps.length - 1) const SizedBox(height: 12),
          ],
        ],
      ),
    );
  }

  // ---- 5. learning -----------------------------------------------------------

  Widget _learningCard(ModelInfo m) {
    final warm = m.warmupDays <= 0 ? 1.0 : (m.learnedDays / m.warmupDays).clamp(0.0, 1.0);
    return LsRowCard(children: [
      LsRow(
          title: 'Model in use',
          value: m.fromPanel ? 'Learned on the panel' : 'Written routine (PC)'),
      LsRow(title: 'Live learning', value: m.learning ? 'On' : 'Off'),
      LsRow(
        title: 'Warm-up',
        subtitle: m.learnedDays >= m.warmupDays
            ? 'Complete - warnings are live'
            : '${m.learnedDays} of ${m.warmupDays} days learned. Warnings are '
                'not sent until it is complete.',
        trailing: SizedBox(
          width: 70,
          child: ClipRRect(
            borderRadius: BorderRadius.circular(4),
            child: Stack(children: [
              Container(height: 8, color: LsColors.chipNeutral),
              FractionallySizedBox(
                  widthFactor: warm,
                  child: Container(height: 8, color: LsColors.calm)),
            ]),
          ),
        ),
      ),
      const LsRow(title: 'Memory', value: '28 days'),
      LsRow(
          title: 'Proof at start-up',
          subtitle: 'The panel checks it runs exactly the model the PC '
              'trained, and that its own trainer grows exactly the same forest.',
          value: m.parityOk && m.trainerOk
              ? 'Exact'
              : m.parityOk
                  ? 'Scorer exact'
                  : 'FAILED'),
    ]);
  }
}

/// A half-dial from 0.3 to 1.0, coloured by the model's own lines, with a
/// needle at the last hour's score.
class _GaugePainter extends CustomPainter {
  const _GaugePainter(this.score, this.notice, this.warning, this.critical);

  final double? score;
  final double notice, warning, critical;

  static const lo = 0.3, hi = 1.0;

  double _angle(double v) =>
      math.pi + math.pi * ((v.clamp(lo, hi) - lo) / (hi - lo));

  @override
  void paint(Canvas canvas, Size size) {
    final r = math.min(size.width / 2, size.height) - 8;
    final c = Offset(size.width / 2, size.height - 2);
    final rect = Rect.fromCircle(center: c, radius: r);
    void band(double a, double b, Color col) {
      canvas.drawArc(
          rect,
          _angle(a),
          _angle(b) - _angle(a),
          false,
          Paint()
            ..color = col
            ..style = PaintingStyle.stroke
            ..strokeWidth = 14);
    }

    band(lo, notice, LsColors.calm);
    band(notice, warning, const Color(0xFFE0B100));
    band(warning, critical, LsColors.asking);
    band(critical, hi, LsColors.alarm);

    final s = score;
    if (s == null) return;
    final a = _angle(s);
    final tip = c + Offset(math.cos(a), math.sin(a)) * (r - 4);
    canvas.drawLine(
        c,
        tip,
        Paint()
          ..color = LsColors.text
          ..strokeWidth = 3
          ..strokeCap = StrokeCap.round);
    canvas.drawCircle(c, 6, Paint()..color = LsColors.text);
  }

  @override
  bool shouldRepaint(covariant _GaugePainter old) =>
      old.score != score || old.warning != warning;
}

/// Twenty-four dots in two rows of twelve, coloured by verdict, hollow where
/// the hour was not scored, ringed at the current hour - and a bracket under
/// every two unusual hours in a row, the pattern that sends a warning.
class _DayPainter extends CustomPainter {
  const _DayPainter(this.day, this.now, this.m);

  final List<double?> day;
  final int now;
  final ModelInfo m;

  @override
  void paint(Canvas canvas, Size size) {
    final slot = size.width / 12;
    final rad = math.min(slot * 0.32, 9.0);
    final label = TextPainter(textDirection: TextDirection.ltr);

    Offset at(int h) =>
        Offset(slot * (h % 12) + slot / 2, h < 12 ? 16 : size.height / 2 + 22);

    for (var h = 0; h < 24; h++) {
      final p = at(h);
      final v = h < day.length ? day[h] : null;
      if (v == null) {
        canvas.drawCircle(
            p,
            rad - 1,
            Paint()
              ..color = LsColors.chevron
              ..style = PaintingStyle.stroke
              ..strokeWidth = 1.5);
      } else {
        canvas.drawCircle(p, rad, Paint()..color = InsightsScreen._colour(m.verdictOf(v)));
      }
      if (h == now) {
        canvas.drawCircle(
            p,
            rad + 3,
            Paint()
              ..color = LsColors.text
              ..style = PaintingStyle.stroke
              ..strokeWidth = 1.2);
      }
      if (h % 3 == 0) {
        label.text = TextSpan(
            text: h.toString().padLeft(2, '0'),
            style: const TextStyle(fontSize: 9, color: LsColors.tertiary));
        label.layout();
        label.paint(canvas, p + Offset(-label.width / 2, rad + 4));
      }
    }

    // Brackets: two consecutive hours at or above the warning line.
    final pen = Paint()
      ..color = LsColors.asking
      ..strokeWidth = 2
      ..style = PaintingStyle.stroke;
    for (var h = 1; h < 24 && h < day.length; h++) {
      final a = day[h - 1], b = day[h];
      if (a == null || b == null || a < m.warning || b < m.warning) continue;
      if (h == 12) continue; // across the row break: drawn on neither row
      final p0 = at(h - 1), p1 = at(h);
      final y = p0.dy - rad - 5;
      final path = Path()
        ..moveTo(p0.dx, y + 3)
        ..lineTo(p0.dx, y)
        ..lineTo(p1.dx, y)
        ..lineTo(p1.dx, y + 3);
      canvas.drawPath(path, pen);
    }
  }

  @override
  bool shouldRepaint(covariant _DayPainter old) => true;
}
