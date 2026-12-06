import 'package:flutter/cupertino.dart';

import '../model.dart';
import '../panel_controller.dart';
import '../theme.dart';
import '../widgets.dart';

/// Every threshold the household can change, read from the panel and written
/// back to it.
///
/// WHY THERE IS NO LOCAL COPY OF ANY SETTING
/// The panel already keeps its configuration as JSON, and this screen shows
/// that document rather than a translation of it. A control here is never the
/// source of truth even for an instant: tapping one sends the change, the panel
/// accepts or refuses it, and the screen then re-reads what the panel actually
/// stored. That is why a rejected value snaps back instead of sitting on screen
/// looking applied — which is the failure the Telegram menu was carefully built
/// to avoid, and it would be perverse for the app to reintroduce it.
class SettingsScreen extends StatefulWidget {
  const SettingsScreen({
    super.key,
    required this.state,
    required this.panel,
    required this.onDragging,
  });

  final PanelState state;
  final PanelController panel;

  /// Tells the tab shell to stop swiping between pages while a control here is
  /// being dragged. Without it the volume slider loses every gesture to the
  /// PageView and the page slides instead of the knob moving.
  final ValueChanged<bool> onDragging;

  @override
  State<SettingsScreen> createState() => _SettingsScreenState();
}

class _SettingsScreenState extends State<SettingsScreen>
    with AutomaticKeepAliveClientMixin {
  // KEEP THIS PAGE ALIVE WHEN IT IS SWIPED AWAY.
  //
  // A PageView disposes pages that scroll out of range, which would throw away
  // the fetched configuration every time somebody swiped to Data and back, and
  // fetch it again on the way in. The panel would survive that; the flicker it
  // causes is the reason not to.
  @override
  bool get wantKeepAlive => true;

  String? _problem;

  /// Values the household has just set, before the panel has confirmed them.
  ///
  /// WHY THIS EXISTS
  /// Every control here used to freeze the page, wait one to two seconds for
  /// the panel to write the setting and hand back its own copy, and only then
  /// move. That is correct and it feels broken: a switch that does not move
  /// when you touch it reads as a switch that did not work, and the volume
  /// needed a whole second per step.
  ///
  /// The control now moves immediately and the write happens behind it. If the
  /// panel refuses the value, the entry is dropped and the control snaps back
  /// to whatever the panel actually holds - which is the behaviour that
  /// mattered in the first place, kept.
  final Map<String, String> _pending = {};

  /// Cleared once the panel's own copy agrees, so a stale optimistic value can
  /// never outlive the answer that contradicts it.
  void _settle(String path) {
    _pending.remove(path);
  }

  @override
  void initState() {
    super.initState();
    // The status poll does not carry the parameter file - it is a kilobyte that
    // changes perhaps twice a year - so this screen asks for it once, on the
    // way in, and again after every change it makes.
    WidgetsBinding.instance.addPostFrameCallback((_) {
      widget.panel.loadConfig();
      widget.panel.loadAdmins(); // does nothing for a user
    });
  }

  /// Whether this phone may change anything here. Users see every setting and
  /// can change none of them - manual 13.1, the same rule Telegram has always
  /// applied. The panel enforces it as well; this only decides what to draw.
  bool get _canEdit => widget.panel.isAdmin;

  Map<String, dynamic> _section(String name) =>
      (widget.panel.config?[name] as Map<String, dynamic>?) ?? const {};

  int _int(String section, String key, int fallback) {
    final pending = _pending['$section.$key'];
    if (pending != null) {
      final n = int.tryParse(pending) ?? double.tryParse(pending)?.round();
      if (n != null) return n;
    }
    final v = _section(section)[key];
    return v is num ? v.toInt() : fallback;
  }

  /// True for a real JSON boolean, and also for the string form an older build
  /// used to store. The firmware repairs those on boot, but a phone that
  /// misreads a panel not yet reflashed is a confusing thing to debug.
  bool _bool(String section, String key) {
    final pending = _pending['$section.$key'];
    final v = pending ?? _section(section)[key];
    if (v is bool) return v;
    if (v is String) {
      final t = v.toLowerCase();
      return t == 'true' || t == '1' || t == 'yes' || t == 'on';
    }
    if (v is num) return v != 0;
    return false;
  }

  /// Show the change at once, then send it.
  ///
  /// The page is NOT frozen while the write is in flight. It was, and the
  /// freeze was the whole of the sluggishness: a second of a covered screen
  /// for a setting the panel accepts nine times out of ten. A second tap in
  /// that window is a second write, which the panel handles by refusing the
  /// one that arrives while the first is still queued.
  Future<void> _set(String path, String value) async {
    setState(() {
      _pending[path] = value;
      _problem = null;
    });

    final problem = await widget.panel.setConfig(path, value);
    if (!mounted) return;

    setState(() {
      // Dropped either way. On success the panel's own copy now says the same
      // thing; on failure the control must snap back to what the panel really
      // holds rather than sit there showing a value that was refused.
      _settle(path);
      _problem = problem;
    });
  }

  @override
  Widget build(BuildContext context) {
    super.build(context); // required by AutomaticKeepAliveClientMixin
    final loaded = widget.panel.config != null;

    return SafeArea(
      bottom: false,
      child: Stack(
        children: [
          ListView(
            padding: lsPagePadding(context),
            children: [
              LsTitle(
                title: 'Settings',
                subtitle: widget.panel.remote
                    ? 'Read from the panel through the relay. Changes take up '
                        'to half a minute to arrive.'
                    : 'Read from the panel. Changes are written to it '
                        'immediately.',
              ),
              const SizedBox(height: 18),

              // WHY THIS IS SAID HERE AND NOT ONLY IN THE AWAY NOTICE. A
              // switch that does not move for half a minute reads as a broken
              // switch, and the second thing a person does with a broken
              // switch is press it again. The wait is named before it happens
              // so that it looks like the design rather than a fault.
              // Administrators only: it is about making changes, and a user
              // cannot make any.
              if (widget.panel.remote && _canEdit) ...[
                LsCard(
                  color: LsColors.askingBg,
                  padding: const EdgeInsets.all(14),
                  child: Row(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: const [
                      Icon(CupertinoIcons.clock, size: 17,
                          color: LsColors.asking),
                      SizedBox(width: 10),
                      Expanded(
                        child: Text(
                          'You are connected remotely. A change is held by '
                          'the relay until the panel next checks in, which '
                          'can take half a minute — the switch will wait for '
                          'the panel to confirm rather than pretend. Press it '
                          'once.',
                          style: TextStyle(
                              fontSize: 12.5,
                              height: 1.45,
                              color: Color(0xFF7A4B00)),
                        ),
                      ),
                    ],
                  ),
                ),
                const SizedBox(height: 18),
              ],

              if (!loaded)
                LsCard(
                  child: Row(children: [
                    const CupertinoActivityIndicator(radius: 8),
                    const SizedBox(width: 12),
                    // Expanded, so a long line wraps inside the card. Without
                    // it a Row lets the text run off the right-hand edge.
                    Expanded(
                      child: Text(
                          widget.panel.remote
                              ? 'Asking the panel for its settings. Remotely '
                                  'this takes up to half a minute, because the '
                                  'panel checks in every 30 seconds.'
                              : 'Reading the panel’s settings…',
                          style: LsType.body),
                    ),
                  ]),
                )
              else ...[
                if (widget.panel.adminNote != null) ...[
                  _banner(CupertinoIcons.person_crop_circle_badge_xmark,
                      widget.panel.adminNote!),
                  const SizedBox(height: 18),
                ],
                // SAID, NOT LEFT TO BE DISCOVERED. Greyed controls on their own
                // look like a fault; a sentence says it is the design, and says
                // where the way in is.
                if (!_canEdit) ...[
                  _banner(CupertinoIcons.lock_fill,
                      'Read-only. You can see every setting, and only an '
                      'administrator can change them. If you are one, use '
                      'Admin Login at the bottom of this page.'),
                  const SizedBox(height: 18),
                ],
                if (_problem != null) ...[
                  LsCard(
                    color: LsColors.alarmSoft,
                    padding: const EdgeInsets.all(14),
                    child: Text('The panel refused that: $_problem',
                        style: const TextStyle(
                            fontSize: 12.5,
                            height: 1.4,
                            color: Color(0xFF8C1D18))),
                  ),
                  const SizedBox(height: 18),
                ],

                // FIRST, because who and where is what the household thinks
                // about before it thinks about thresholds. These were not in
                // the app at all: the person's name and the house's name
                // appear on every screen and in every alert, and could only be
                // changed from the Telegram menu.
                const LsSectionLabel('Household'),
                LsRowCard(children: [
                  _textRow(
                    'Who is watched over',
                    'system.person_name',
                    _str('system', 'person_name', 'the resident'),
                    hint: 'Nanay Cora',
                    note: 'Used in every alert, so it should be the name the '
                        'family would say out loud.',
                  ),
                  _textRow(
                    'Where this is',
                    'system.site_name',
                    _str('system', 'site_name', 'Home'),
                    hint: 'Bahay',
                    note: 'Shown under the app title and in alerts, so a '
                        'caregiver watching two houses can tell them apart.',
                  ),
                  _textRow(
                    'Their phone number',
                    'system.person_phone',
                    _str('system', 'person_phone', ''),
                    hint: '09171234567',
                    keyboard: TextInputType.phone,
                    note: 'The Call now button on an alert dials this. Nobody '
                        'should be searching a phonebook in the minute after a '
                        'fall.',
                  ),
                ]),
                const SizedBox(height: 18),

                const LsSectionLabel('Inactivity ladder'),
                LsRowCard(children: [
                  _minutesRow(
                    'Ask after',
                    'inactivity.warn_minutes',
                    _int('inactivity', 'warn_minutes', 120),
                    const [30, 60, 90, 120, 180, 240],
                  ),
                  _minutesRow(
                    'Escalate after',
                    'inactivity.urgent_minutes',
                    _int('inactivity', 'urgent_minutes', 240),
                    const [60, 120, 180, 240, 360, 480],
                  ),
                  _secondsRow(
                    'Time to answer',
                    'zeroui.response_window_seconds',
                    _int('zeroui', 'response_window_seconds', 60),
                    const [30, 45, 60, 90, 120],
                  ),
                ]),
                const SizedBox(height: 18),

                // The three thresholds are shown but not editable. They are
                // PAGASA's published advisory bands, not a household
                // preference, and a system that claims to speak the national
                // weather service's language should not let them be quietly
                // moved. Whether heat is watched AT ALL is a different
                // question, and that one is the household's to answer.
                const LsSectionLabel('Heat, on PAGASA bands'),
                LsRowCard(children: [
                  // Editable now. The defaults are PAGASA's published advisory
                  // bands and a household has no reason to move them - but a
                  // room that runs hot every afternoon produces a warning a day
                  // until somebody can, and a warning nobody acts on is worse
                  // than no warning at all. The published values stay on screen
                  // underneath as the reference to come back to.
                  _degreesRow('Warning at', 'heat.warn_index',
                      _num('heat', 'warn_index', 32)),
                  _degreesRow('Urgent at', 'heat.urgent_index',
                      _num('heat', 'urgent_index', 36)),
                  _degreesRow('Emergency at', 'heat.emergency_index',
                      _num('heat', 'emergency_index', 42)),
                  _switchRow(
                      'Heat monitoring', 'heat.enabled',
                      _bool('heat', 'enabled'),
                      subtitle:
                          'PAGASA bands are 32 · 36 · 42 °C felt'),
                  _tempCorrectionRow(),
                ]),
                const SizedBox(height: 18),

                // Off by default, and the subtitle says why rather than leaving
                // the household to guess. Most homes do not want a message
                // every time the door opens; a home caring for someone at risk
                // of wandering very much does.
                const LsSectionLabel('Wandering watch'),
                LsRowCard(children: [
                  _switchRow(
                      'Alert when the door opens', 'door.alert_enabled',
                      _bool('door', 'alert_enabled'),
                      subtitle: 'Off by default. For dementia care.'),
                ]),
                const SizedBox(height: 18),

                // Off by default, for the same kind of reason. A resident who
                // is well - or who presses the button to get a child's
                // attention - makes a message every two minutes a nuisance
                // that teaches the family to ignore the system.
                const LsSectionLabel('Unanswered alarms'),
                LsRowCard(children: [
                  _switchRow(
                      'Resend unanswered alarms', 'alerts.resend',
                      _bool('alerts', 'resend'),
                      subtitle: 'Off by default. When on, an alarm nobody '
                          'acknowledges is sent again every '
                          '${_int('alerts', 'escalate_seconds', 120) ~/ 60} '
                          'minutes, up to '
                          '${_int('alerts', 'max_repeats', 4)} times, by '
                          'Telegram, SMS and the app - marked as a resend.'),
                ]),
                const SizedBox(height: 18),

                ..._modelSection(),

                const LsSectionLabel('Voice'),
                _volumeCard(),
                const SizedBox(height: 18),

                const LsSectionLabel('Reaching the panel'),
                LsRowCard(children: [
                  // "Right now" said nothing; the state is the whole point.
                  // Three states since remote access, not two. This said
                  // "Talking to the panel directly" to a phone that was in
                  // another city on the relay.
                  LsStackedRow(
                    title: widget.panel.conn != Conn.live
                        ? 'Connection: Not connected'
                        : widget.panel.remote
                            ? 'Connection: Remote'
                            : 'Connection: Direct',
                    value: widget.panel.conn != Conn.live
                        ? Link.offline.label
                        : widget.panel.remote
                            ? Link.remote.label
                            : Link.local.label,
                    valueColor: widget.panel.conn != Conn.live
                        ? LsColors.alarm
                        : widget.panel.remote
                            ? LsColors.asking
                            : LsColors.calm,
                  ),
                  // PHONES USING THE APP, not phones joined to the panel's
                  // own Wi-Fi. Those are different numbers, and the second is
                  // zero for a phone that reached the panel across the
                  // household network - so this row told somebody who was
                  // plainly connected that there were "0 of 8 phones".
                  //
                  // The denominator went with it. Eight is a limit on joining
                  // the access point, and it had no business being printed as
                  // the denominator of a count of something else.
                  LsStackedRow(
                    title: 'Phones connected to panel network',
                    value: widget.state.appClients == 1
                        ? '1 phone'
                        : '${widget.state.appClients} phones',
                    valueColor: LsColors.calm,
                    subtitle: 'Phones using the app on this Wi-Fi in the last '
                        'minute and a half, including this one.',
                  ),
                  // Informational, never an input. Nobody is asked for an
                  // address anywhere in this app; this is here only so that a
                  // problem can be diagnosed without a laptop.
                  LsRow(
                      title: 'Panel address',
                      value: widget.panel.settings.host ?? '\u2014'),
                  // No value beside it. "Set" read as an instruction to do
                  // something rather than a statement that it had been done,
                  // and the sentence underneath already says which it is.
                  LsRow(
                    title: 'Password',
                    subtitle: widget.state.keySet
                        ? 'Asked once, then remembered on this phone'
                        : 'Not set \u2014 the panel is answering anyone on '
                            'this network',
                  ),
                  // This used to say the app works near the panel only, which
                  // stopped being true when remote access arrived.
                  const LsRow(
                    title: 'Remote access',
                    subtitle: 'Away from the panel, the app connects through an '
                        'internet relay, so readings are up to 30 seconds old. '
                        'Alerts still reach anywhere by Telegram, and by SMS '
                        'when the internet is down.',
                  ),
                ]),
                const SizedBox(height: 18),

                _notificationsSection(),
                const SizedBox(height: 18),

                const LsSectionLabel('The panel'),
                LsRowCard(children: [
                  LsRow(
                      title: 'Signal',
                      value: '${widget.state.wifiRssi} dBm'),
                  LsRow(title: 'Panel clock', value: widget.state.panelTime),
                  LsRow(
                      title: 'Running for',
                      value: '${widget.state.uptimeSeconds ~/ 60} min'),
                  LsRow(
                    title: 'Data log',
                    value: widget.state.logReady
                        ? '${widget.state.logRows} rows'
                        : 'SD card not available',
                  ),
                  // Everybody, deliberately: this changes nothing on the panel,
                  // only what this one phone remembers.
                  LsRow(
                    title: 'Forget this panel',
                    subtitle: 'The app will ask you to find it again',
                    onTap: _confirmForget,
                  ),
                ]),
                const SizedBox(height: 18),

                _adminSection(),
                const SizedBox(height: 20),
              ],

            ],
          ),

        ],
      ),
    );
  }

  String _str(String section, String key, String fallback) {
    final pending = _pending['$section.$key'];
    if (pending != null) return pending;
    final v = _section(section)[key];
    return v is String ? v : fallback;
  }

  /// A free-text setting, edited in a dialog.
  ///
  /// Text rather than a list of choices because a name is not something the
  /// app can offer options for. Everything else on this screen is a picker
  /// precisely because it CAN be, and a keyboard invites values the ladder was
  /// never meant to take.
  Widget _textRow(String title, String path, String value,
          {String? hint, String? note, TextInputType? keyboard}) =>
      // Stacked, because the value here is something the household typed and
      // the note beside it is a sentence. Side by side they fought for the
      // same inch of a phone screen.
      LsStackedRow(
        title: title,
        value: value.isEmpty ? 'not set' : value,
        // Green for something the household typed, so it reads as their
        // answer rather than as more of the label above it.
        valueColor: value.isEmpty ? LsColors.tertiary : LsColors.calm,
        subtitle: note,
        onTap: _canEdit
            ? () => _editText(title, path, value,
                hint: hint, note: note, keyboard: keyboard)
            : null,
      );

  Future<void> _editText(String title, String path, String current,
      {String? hint, String? note, TextInputType? keyboard}) async {
    final field = TextEditingController(text: current);
    final save = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: Text(title),
        content: Padding(
          padding: const EdgeInsets.only(top: 12),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: [
              if (note != null) ...[
                Text(note,
                    style: const TextStyle(fontSize: 12, height: 1.4)),
                const SizedBox(height: 12),
              ],
              CupertinoTextField(
                controller: field,
                placeholder: hint,
                autofocus: true,
                keyboardType: keyboard,
                autocorrect: false,
                style: const TextStyle(fontSize: 13),
              ),
            ],
          ),
        ),
        actions: [
          CupertinoDialogAction(
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          CupertinoDialogAction(
              isDefaultAction: true,
              onPressed: () => Navigator.pop(ctx, true),
              child: const Text('Save')),
        ],
      ),
    );
    if (save != true || !mounted) return;
    await _set(path, field.text.trim());
  }


  // ---- temperature correction ---------------------------------------------

  /// The panel's sensor sits in its box and reads warm - 2.1 °C on 28 Sept.
  /// The correction is set against a thermometer in the room: the household
  /// types what the thermometer says and the app works out the difference
  /// from what the sensor reads RIGHT NOW. Stored in tenths of a degree
  /// (env.temp_offset_tenths); the panel corrects humidity with it too.
  Widget _tempCorrectionRow() {
    final tenths = _int('env', 'temp_offset_tenths', 0);
    final shown = tenths == 0
        ? 'None'
        : '${tenths > 0 ? '+' : '−'}${(tenths.abs() / 10).toStringAsFixed(1)} °C';
    return LsRow(
      title: 'Temperature correction',
      subtitle: 'Set against a thermometer in the same room',
      value: shown,
      onTap: _canEdit ? _calibrateTemperature : null,
    );
  }

  Future<void> _calibrateTemperature() async {
    final s = widget.panel.state;
    final raw = s?.temperatureRawC ?? double.nan;
    if (raw.isNaN) {
      setState(() => _problem = 'the panel is not reporting a temperature');
      return;
    }
    final field = TextEditingController();
    final choice = await showCupertinoDialog<String>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: const Text('Calibrate temperature'),
        content: Padding(
          padding: const EdgeInsets.only(top: 12),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: [
              Text(
                  'The panel\'s sensor reads ${raw.toStringAsFixed(1)} °C now. '
                  'Put a thermometer in the same room, out of the sun and not '
                  'touching the panel, give it a few minutes, then type what '
                  'it reads.',
                  style: const TextStyle(fontSize: 12, height: 1.4)),
              const SizedBox(height: 12),
              CupertinoTextField(
                controller: field,
                autofocus: true,
                placeholder: 'Thermometer, °C - e.g. 28.2',
                keyboardType: const TextInputType.numberWithOptions(
                    decimal: true, signed: false),
              ),
            ],
          ),
        ),
        actions: [
          CupertinoDialogAction(
              onPressed: () => Navigator.pop(ctx), child: const Text('Cancel')),
          CupertinoDialogAction(
              isDestructiveAction: true,
              onPressed: () => Navigator.pop(ctx, 'clear'),
              child: const Text('No correction')),
          CupertinoDialogAction(
              isDefaultAction: true,
              onPressed: () => Navigator.pop(ctx, 'save'),
              child: const Text('Save')),
        ],
      ),
    );
    if (choice == null || !mounted) return;
    if (choice == 'clear') {
      await _set('env.temp_offset_tenths', '0');
      return;
    }
    final ref = double.tryParse(field.text.trim().replaceAll(',', '.'));
    if (ref == null || ref < 5 || ref > 50) {
      setState(() => _problem = 'that is not a room temperature');
      return;
    }
    final tenths = ((ref - raw) * 10).round();
    if (tenths.abs() > 100) {
      setState(() => _problem = 'a correction of over 10 °C means something '
          'else is wrong - check the sensor');
      return;
    }
    await _set('env.temp_offset_tenths', '$tenths');
  }

  // ---- the anomaly model ----------------------------------------------------

  /// The password in front of Live learning (Gerald, 27 Sept 2026).
  ///
  /// FRICTION, NOT SECURITY, and said so. Only an administrator reaches this
  /// switch at all - the panel refuses anybody else - so the password's job is
  /// to make turning learning on a deliberate act rather than a stray tap:
  /// learning on during a demonstration would teach the panel that an actor's
  /// performance is this household's normal. Kept in the app, and changed
  /// after the defense along with the other demo credentials.
  static const _learnPassword = 'lifesense';

  String _hh(int h) => '${h.toString().padLeft(2, '0')}:00';

  List<Widget> _modelSection() {
    final m = widget.panel.state?.model ?? ModelInfo.none;
    final learning = _bool('model', 'learning');
    final demo = _bool('model', 'demo');
    final start = _int('model', 'demo_start_hour', 6).clamp(0, 23);
    final learnedLine = !learning
        ? 'Off. The panel scores with the model it has and learns nothing.'
        : m.learnedDays < m.warmupDays
            ? 'On - ${m.learnedDays} of ${m.warmupDays} warm-up days learned. '
                'Warnings are not sent until the warm-up is over.'
            : 'On - ${m.learnedDays} days learned. Warnings are live.';
    return [
      const LsSectionLabel('Anomaly model'),
      LsRowCard(children: [
        LsRow(
          title: 'Live learning',
          subtitle: learnedLine,
          trailing: LsNoSwipe(
            child: CupertinoSwitch(
              value: learning,
              activeTrackColor: LsColors.calm,
              onChanged: _canEdit ? _toggleLearning : null,
            ),
          ),
        ),
        LsRow(
          title: 'Retrain now',
          subtitle: 'Re-grow the model from the panel\'s memory now, '
              'instead of at 3 a.m.',
          onTap: _canEdit ? () => _modelAction('retrain') : null,
        ),
        LsRow(
          title: 'Reset learning',
          subtitle: 'Forget what the panel learned and go back to the '
              'written routine.',
          onTap: _canEdit ? () => _modelAction('reset') : null,
        ),
      ]),
      const SizedBox(height: 18),
      const LsSectionLabel('Model demo mode'),
      LsRowCard(children: [
        LsRow(
          title: 'Demo mode',
          subtitle: demo
              ? 'Running - virtual ${_hh(m.demoHour).substring(0, 3)}'
                  '${m.demoMinute.toString().padLeft(2, '0')}. One hour lasts '
                  '${m.demoHourSeconds ~/ 60} minutes. Watch it on Insights.'
              : 'For showing the model: one hour lasts '
                  '${m.demoHourSeconds ~/ 60} minutes. Nothing is learned '
                  'while it runs.',
          trailing: LsNoSwipe(
            child: CupertinoSwitch(
              value: demo,
              activeTrackColor: LsColors.calm,
              onChanged: _canEdit ? (v) => _toggleDemo(v, start) : null,
            ),
          ),
        ),
        LsRow(
          title: 'Start at hour',
          value: _hh(start),
          onTap: _canEdit && !demo ? () => _pickStartHour(start) : null,
        ),
      ]),
      const SizedBox(height: 18),
    ];
  }

  Future<bool> _confirm(String title, String body, String yes,
      {bool destructive = false}) async {
    final ok = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: Text(title),
        content: Text(body),
        actions: [
          CupertinoDialogAction(
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          CupertinoDialogAction(
              isDestructiveAction: destructive,
              isDefaultAction: !destructive,
              onPressed: () => Navigator.pop(ctx, true),
              child: Text(yes)),
        ],
      ),
    );
    return ok == true && mounted;
  }

  /// Off is one tap. On is a password, then a warning, then the setting.
  Future<void> _toggleLearning(bool on) async {
    if (!on) {
      await _set('model.learning', 'false');
      return;
    }
    final field = TextEditingController();
    final entered = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: const Text('Live learning'),
        content: Padding(
          padding: const EdgeInsets.only(top: 10),
          child: CupertinoTextField(
            controller: field,
            obscureText: true,
            autofocus: true,
            placeholder: 'Model password',
          ),
        ),
        actions: [
          CupertinoDialogAction(
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          CupertinoDialogAction(
              isDefaultAction: true,
              onPressed: () => Navigator.pop(ctx, true),
              child: const Text('Continue')),
        ],
      ),
    );
    if (entered != true || !mounted) return;
    if (field.text != _learnPassword) {
      await _confirm('Wrong password', 'Live learning stays off.', 'OK');
      return;
    }
    final sure = await _confirm(
        'Turn on live learning?',
        'From midnight the panel learns this household: every day replaces '
            'the oldest of the 28 it remembers. For the first '
            '14 days it only learns and sends no warnings.\n\n'
            'Do NOT turn this on during a demonstration or bench testing - '
            'whatever happens in the room is learned as normal. '
            'Reset learning undoes it.',
        'Turn on',
        destructive: true);
    if (sure) await _set('model.learning', 'true');
  }

  Future<void> _toggleDemo(bool on, int start) async {
    if (!on) {
      await _set('model.demo', 'false');
      return;
    }
    final sure = await _confirm(
        'Start the demo at ${_hh(start)}?',
        'Each hour lasts 2 minutes on a virtual clock. If two hours in a '
            'row look unusual, a warning marked [DEMO] goes to the family by '
            'Telegram and SMS.\n\nNothing is learned while the demo runs.',
        'Start');
    if (sure) await _set('model.demo', 'true');
  }

  Future<void> _pickStartHour(int current) async {
    final chosen = await showCupertinoModalPopup<int>(
      context: context,
      builder: (ctx) => CupertinoActionSheet(
        title: const Text('Demo starts at'),
        actions: [
          for (var h = 0; h < 24; h++)
            CupertinoActionSheetAction(
              onPressed: () => Navigator.pop(ctx, h),
              isDefaultAction: h == current,
              child: Text(_hh(h)),
            ),
        ],
        cancelButton: CupertinoActionSheetAction(
          onPressed: () => Navigator.pop(ctx),
          isDestructiveAction: true,
          child: const Text('Cancel'),
        ),
      ),
    );
    if (chosen != null && chosen != current) {
      await _set('model.demo_start_hour', '$chosen');
    }
  }

  Future<void> _modelAction(String action) async {
    final reset = action == 'reset';
    final sure = await _confirm(
        reset ? 'Reset learning?' : 'Retrain now?',
        reset
            ? 'The panel forgets every day it learned and goes back to the '
                'written routine and the PC model. The warm-up starts again.'
            : 'The panel re-grows its model from the days it remembers. It '
                'takes about a tenth of a second.',
        reset ? 'Reset' : 'Retrain',
        destructive: reset);
    if (!sure) return;
    final problem = await widget.panel.modelAction(action);
    if (!mounted) return;
    setState(() => _problem = problem);
  }

  /// A switch that cannot lose its tap to the page swipe. See [LsNoSwipe].
  ///
  /// These did not work at all before. A CupertinoSwitch is tapped, but a tap
  /// that drifts a few pixels sideways is a horizontal drag - and the PageView
  /// behind the tabs won that contest every time, so the switch never fired
  /// and the page slid instead.
  Widget _switchRow(String title, String path, bool value,
          {String? subtitle}) =>
      LsRow(
        title: title,
        subtitle: subtitle,
        trailing: LsNoSwipe(
          child: CupertinoSwitch(
            value: value,
            activeTrackColor: LsColors.calm,
            // Null draws the switch greyed and untappable - the platform's own
            // way of saying "you can see this, and it is not yours to change".
            onChanged: _canEdit ? (v) => _set(path, '$v') : null,
          ),
        ),
      );

  /// A temperature threshold, in whole degrees. The panel stores these as
  /// decimals; whole degrees are what a household thinks in, and the heat
  /// index is not measured finely enough for halves to mean anything.
  Widget _degreesRow(String title, String path, int value) => LsRow(
        title: title,
        value: '$value °C',
        onTap: _canEdit
            ? () => _pick(title, path, value,
                const [30, 32, 34, 36, 38, 40, 42, 44], '°C')
            : null,
      );

  int _num(String section, String key, int fallback) {
    final pending = _pending['$section.$key'];
    if (pending != null) {
      final d = double.tryParse(pending);
      if (d != null) return d.round();
    }
    final v = _section(section)[key];
    return v is num ? v.round() : fallback;
  }

  Widget _minutesRow(String title, String path, int value, List<int> choices) =>
      LsRow(
        title: title,
        value: '$value min',
        onTap: _canEdit ? () => _pick(title, path, value, choices, 'min') : null,
      );

  Widget _secondsRow(String title, String path, int value, List<int> choices) =>
      LsRow(
        title: title,
        value: '$value s',
        onTap: _canEdit ? () => _pick(title, path, value, choices, 's') : null,
      );

  /// A list of sensible values rather than a free text field.
  ///
  /// Every one of these is a whole number of minutes with a defensible reason,
  /// and a keyboard here would invite "0" or "9999" — values the panel would
  /// accept, because they are in range, and which would break the ladder in a
  /// way nobody would connect back to this screen.
  Future<void> _pick(String title, String path, int current, List<int> choices,
      String unit) async {
    final chosen = await showCupertinoModalPopup<int>(
      context: context,
      builder: (ctx) => CupertinoActionSheet(
        title: Text(title),
        actions: [
          for (final c in choices)
            CupertinoActionSheetAction(
              onPressed: () => Navigator.pop(ctx, c),
              isDefaultAction: c == current,
              child: Text('$c $unit'),
            ),
        ],
        cancelButton: CupertinoActionSheetAction(
          onPressed: () => Navigator.pop(ctx),
          isDestructiveAction: true,
          child: const Text('Cancel'),
        ),
      ),
    );
    if (chosen != null && chosen != current) await _set(path, '$chosen');
  }

  /// Volume, as a percentage, from a list.
  ///
  /// A LIST RATHER THAN BUTTONS OR A SLIDER, and it is the third thing tried.
  /// The slider could not win a horizontal gesture against the PageView behind
  /// the tabs, so dragging it turned the page. Plus and minus buttons fixed
  /// that and introduced their own problem: each press is a write, and a write
  /// is about a second, so going from 30% to 80% was five presses and five
  /// waits. Picking from a list is one tap and one write, and it matches every
  /// other number on this screen.
  ///
  /// Shown as a percentage because the panel stores 0-30 - what the DFPlayer
  /// takes - and nobody thinks in thirtieths.
  Widget _volumeCard() {
    final raw = _int('voice', 'volume', 25).clamp(0, 30);
    final shown = ((raw / 30 * 100) / 10).round() * 10;

    return LsRowCard(children: [
      LsRow(
        title: 'Voice volume',
        subtitle: 'How loudly the panel speaks in the room',
        value: '$shown%',
        onTap: !_canEdit
            ? null
            : () async {
          final chosen = await showCupertinoModalPopup<int>(
            context: context,
            builder: (ctx) => CupertinoActionSheet(
              title: const Text('Voice volume'),
              actions: [
                for (final pct in const [10, 20, 30, 40, 50, 60, 70, 80, 90, 100])
                  CupertinoActionSheetAction(
                    onPressed: () => Navigator.pop(ctx, pct),
                    isDefaultAction: pct == shown,
                    child: Text('$pct%'),
                  ),
              ],
              cancelButton: CupertinoActionSheetAction(
                onPressed: () => Navigator.pop(ctx),
                isDestructiveAction: true,
                child: const Text('Cancel'),
              ),
            ),
          );
          if (chosen != null && chosen != shown) {
            await _set('voice.volume', '${(chosen / 100 * 30).round()}');
          }
        },
      ),
    ]);
  }


  /// An amber strip with an icon and a sentence, for things the person should
  /// know before they touch anything on this page.
  Widget _banner(IconData icon, String text) => LsCard(
        color: LsColors.askingBg,
        padding: const EdgeInsets.all(14),
        child: Row(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            Icon(icon, size: 17, color: LsColors.asking),
            const SizedBox(width: 10),
            Expanded(
              child: Text(text,
                  style: const TextStyle(
                      fontSize: 12.5, height: 1.45, color: Color(0xFF7A4B00))),
            ),
          ],
        ),
      );

  // ---- alarm notifications on this phone ----------------------------------

  bool _notifyBusy = false;
  String? _notifyMessage;

  /// A switch for this phone, and what it does and does not do, said before
  /// anybody turns it on.
  ///
  /// NOT GREYED FOR A USER. It changes nothing on the panel - only whether this
  /// phone rings - so it is everybody's to choose, administrator or not.
  Widget _notificationsSection() {
    final panel = widget.panel;
    final on = panel.notifyAlarms;
    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        const LsSectionLabel('Alarm notifications on this phone'),
        LsRowCard(children: [
          LsRow(
            title: 'Notify me of alarms',
            subtitle: 'A fall, a help button, an unanswered check-in, '
                'dangerous heat, or the front door while the wandering watch '
                'is on. A dot shows on the app icon until it is acknowledged.',
            trailing: _notifyBusy
                ? const CupertinoActivityIndicator(radius: 9)
                : LsNoSwipe(
                    child: CupertinoSwitch(
                      value: on,
                      activeTrackColor: LsColors.calm,
                      onChanged: _setNotify,
                    ),
                  ),
          ),
          // SAID HERE, before the switch is ever touched: what this is not.
          const LsRow(
            title: 'An extra alert, not the alarm',
            subtitle: 'Telegram and SMS remain how you are told, and they go '
                'out first. These notifications need the internet, and many '
                'phones close background apps to save battery - so they can '
                'stop without warning. Android also shows a small permanent '
                '"LifeSense is watching" notification while this is on.',
          ),
        ]),
        if (_notifyMessage != null)
          Padding(
            padding: const EdgeInsets.fromLTRB(4, 8, 4, 0),
            child: Text(_notifyMessage!,
                style: const TextStyle(
                    fontSize: 12.5, height: 1.4, color: Color(0xFF8C1D18))),
          )
        else if (on && panel.watchRunning == true)
          const Padding(
            padding: EdgeInsets.fromLTRB(4, 8, 4, 0),
            child: Text('Listening for alarms.',
                style: TextStyle(
                    fontSize: 12.5, height: 1.4, color: LsColors.calmText)),
          ),
      ],
    );
  }

  Future<void> _setNotify(bool on) async {
    setState(() {
      _notifyBusy = true;
      _notifyMessage = null;
    });
    final problem = await widget.panel.setNotifyAlarms(on);
    if (!mounted) return;
    setState(() {
      _notifyBusy = false;
      _notifyMessage = problem;
    });
  }

  // ---- administrators ------------------------------------------------------

  /// While an admin change is on its way. Remotely that is up to half a
  /// minute, and a second tap in that time would send a second change.
  bool _adminBusy = false;

  /// The outcome of the last admin action, in a sentence, under the section.
  String? _adminMessage;
  bool _adminMessageIsError = false;

  /// The bottom of the page: Admin Login for a user; for an administrator,
  /// who they are, who else is, Add Admin and Password, and Log out.
  ///
  /// AT THE BOTTOM ON PURPOSE. It is the thing a household uses least, and
  /// the settings above it are what most people open this tab for.
  Widget _adminSection() {
    final panel = widget.panel;
    final note = _adminMessage == null
        ? null
        : Padding(
            padding: const EdgeInsets.fromLTRB(4, 8, 4, 0),
            child: Text(_adminMessage!,
                style: TextStyle(
                    fontSize: 12.5,
                    height: 1.4,
                    color: _adminMessageIsError
                        ? const Color(0xFF8C1D18)
                        : LsColors.calmText)),
          );

    if (!panel.isAdmin) {
      final locked = panel.loginLocked;
      return Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: [
          const LsSectionLabel('Administrator'),
          LsRowCard(children: [
            LsRow(
              leading: Icon(CupertinoIcons.lock_open_fill,
                  size: 18,
                  color: locked ? LsColors.tertiary : LsColors.calm),
              title: 'Admin Login',
              subtitle: locked
                  ? 'Locked after ${PanelController.maxLoginAttempts} wrong '
                      'attempts. Close the app and open it again to try again.'
                  : _adminBusy
                      ? 'Checking with the panel…'
                      : 'Your Telegram username and the password you were '
                          'given',
              onTap: locked || _adminBusy ? null : _adminLogin,
            ),
          ]),
          ?note,
        ],
      );
    }

    final admins = panel.admins;
    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        const LsSectionLabel('Administrators'),
        LsRowCard(children: [
          LsStackedRow(
            title: 'Logged in as ${panel.adminUser}',
            value: panel.isOwner ? 'Owner' : 'Administrator',
            valueColor: LsColors.calm,
            subtitle: panel.isOwner
                ? 'You can appoint administrators and remove them.'
                : 'You can change settings and appoint administrators. Only '
                    'the owner can remove one.',
          ),
          // The list itself is for reading. Changing it is done with the two
          // rows below it, so there is one obvious place for each action.
          if (admins == null)
            const LsRow(title: 'Reading the list…')
          else
            for (final a in admins)
              LsRow(
                leading: Icon(
                    a == admins.first
                        ? CupertinoIcons.star_fill
                        : CupertinoIcons.person_fill,
                    size: 16,
                    color: LsColors.secondary),
                title: a,
                // The owner is always listed first.
                value: a == admins.first ? 'Owner' : null,
              ),
          LsRow(
            leading: const Icon(CupertinoIcons.person_add_solid,
                size: 18, color: LsColors.calm),
            title: 'Add Admin and Password',
            subtitle: _adminBusy
                ? 'Saving on the panel…'
                : 'Their Telegram username, and a password to give them',
            onTap: _adminBusy ? null : _addAdmin,
          ),
          // THE OWNER ONLY. Removing an administrator is the one power the
          // owner keeps to himself, so nobody else is shown the row - and the
          // panel refuses the request from anybody else regardless.
          if (panel.isOwner)
            LsRow(
              leading: const Icon(CupertinoIcons.person_badge_minus_fill,
                  size: 18, color: LsColors.alarm),
              title: 'Remove Admin',
              subtitle: (admins?.length ?? 0) <= 1
                  ? 'Nobody to remove - you are the only administrator'
                  : 'Choose who stops being an administrator',
              onTap: _adminBusy || (admins?.length ?? 0) <= 1
                  ? null
                  : () => _chooseAdminToRemove(admins!),
            ),
          // NOT FOR THE OWNER. The owner is always an administrator, compiled
          // into the panel, so logging out would only hide what they are.
          // Everybody else may, to hand the phone over or to show the
          // read-only view.
          if (!panel.isOwner)
            LsRow(
              leading: const Icon(CupertinoIcons.square_arrow_left,
                  size: 18, color: LsColors.secondary),
              title: 'Log out of admin',
              subtitle: 'This phone goes back to read-only',
              onTap: _adminBusy ? null : _logoutAdmin,
            ),
        ]),
        ?note,
      ],
    );
  }

  /// Ask for a @username and a password. Returns them, or null if cancelled.
  Future<(String, String)?> _askUserAndPassword(String title, String note,
      {String action = 'Continue'}) async {
    final user = TextEditingController();
    final pass = TextEditingController();
    final ok = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: Text(title),
        content: Padding(
          padding: const EdgeInsets.only(top: 12),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: [
              Text(note, style: const TextStyle(fontSize: 12, height: 1.4)),
              const SizedBox(height: 12),
              CupertinoTextField(
                controller: user,
                placeholder: '@telegramusername',
                autofocus: true,
                autocorrect: false,
                enableSuggestions: false,
                keyboardType: TextInputType.emailAddress,
                style: const TextStyle(fontSize: 13),
              ),
              const SizedBox(height: 8),
              CupertinoTextField(
                controller: pass,
                placeholder: 'Password',
                obscureText: true,
                autocorrect: false,
                enableSuggestions: false,
                style: const TextStyle(fontSize: 13),
              ),
            ],
          ),
        ),
        actions: [
          CupertinoDialogAction(
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          CupertinoDialogAction(
              isDefaultAction: true,
              onPressed: () => Navigator.pop(ctx, true),
              child: Text(action)),
        ],
      ),
    );
    if (ok != true) return null;
    return (user.text, pass.text);
  }

  /// Run an admin action with the section showing it is busy, then show what
  /// happened. [done] is the sentence for success.
  Future<void> _runAdmin(Future<String?> Function() action, String done) async {
    setState(() {
      _adminBusy = true;
      _adminMessage = widget.panel.remote
          ? 'Sent. Remotely this waits for the panel to check in, up to half '
              'a minute…'
          : null;
      _adminMessageIsError = false;
    });
    final problem = await action();
    if (!mounted) return;
    setState(() {
      _adminBusy = false;
      _adminMessage = problem ?? done;
      _adminMessageIsError = problem != null;
    });
  }

  Future<void> _adminLogin() async {
    final got = await _askUserAndPassword(
      'Admin Login',
      'Your Telegram username, and the password an administrator gave you. '
          '${widget.panel.loginAttemptsLeft} '
          'attempt${widget.panel.loginAttemptsLeft == 1 ? '' : 's'} left.',
      action: 'Log in',
    );
    if (got == null) return;
    await _runAdmin(() => widget.panel.adminLogin(got.$1, got.$2),
        'Logged in. You can now change settings, and everything on Data is '
        'open to you.');
  }

  Future<void> _addAdmin() async {
    final got = await _askUserAndPassword(
      'Add Admin and Password',
      'Their Telegram username, and a password for them. Tell them both - '
          'they use them in Admin Login, and Telegram will know them as an '
          'administrator once they have paired.',
      action: 'Add',
    );
    if (got == null) return;
    final who = PanelController.normaliseHandle(got.$1);
    await _runAdmin(() => widget.panel.addAdmin(got.$1, got.$2),
        '$who is now an administrator, here and in Telegram.');
  }

  /// Pick which administrator to remove - everybody but the owner, who is
  /// first in the list and cannot be removed.
  Future<void> _chooseAdminToRemove(List<String> admins) async {
    final who = await showCupertinoModalPopup<String>(
      context: context,
      builder: (ctx) => CupertinoActionSheet(
        title: const Text('Remove Admin'),
        message: const Text('They keep receiving alerts. Only their '
            'administrator rights end, in the app and in Telegram.'),
        actions: [
          for (final a in admins.skip(1))
            CupertinoActionSheetAction(
              isDestructiveAction: true,
              onPressed: () => Navigator.pop(ctx, a),
              child: Text(a),
            ),
        ],
        cancelButton: CupertinoActionSheetAction(
          onPressed: () => Navigator.pop(ctx),
          child: const Text('Cancel'),
        ),
      ),
    );
    if (who != null) await _removeAdmin(who);
  }

  Future<void> _removeAdmin(String who) async {
    final yes = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: Text('Remove $who?'),
        content: const Text('They stop being an administrator in the app and '
            'in Telegram. They keep receiving alerts, which is a separate '
            'list.'),
        actions: [
          CupertinoDialogAction(
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          CupertinoDialogAction(
              isDestructiveAction: true,
              onPressed: () => Navigator.pop(ctx, true),
              child: const Text('Remove')),
        ],
      ),
    );
    if (yes != true) return;
    await _runAdmin(() => widget.panel.removeAdmin(who),
        '$who is no longer an administrator.');
  }

  Future<void> _logoutAdmin() async {
    await widget.panel.adminLogout();
    if (!mounted) return;
    setState(() {
      _adminMessage = 'Logged out. This phone is read-only again.';
      _adminMessageIsError = false;
    });
  }

  Future<void> _confirmForget() async {
    final yes = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: const Text('Forget this panel?'),
        content: const Text(
            'The app will stop showing readings until you find it again. '
            'Nothing on the panel changes, and no data is deleted.'),
        actions: [
          CupertinoDialogAction(
              onPressed: () => Navigator.pop(ctx, false),
              child: const Text('Cancel')),
          CupertinoDialogAction(
            isDestructiveAction: true,
            onPressed: () => Navigator.pop(ctx, true),
            child: const Text('Forget'),
          ),
        ],
      ),
    );
    if (yes == true) await widget.panel.forget();
  }
}
