/// What the app knows about the panel, and where it gets it.
///
/// WHY THE SHAPES ARE HERE AND NOT INSIDE THE SCREENS
/// This file defines the shape the screens render and two ways of filling it:
/// [PanelState.fromJson], which is what the panel actually serves, and
/// [PanelSource.mock], which is a fixed instance for the widget tests and for
/// working on the interface with the panel switched off. No screen knows which
/// one it was given, which is what kept the whole interface buildable during
/// the weeks the boards were at the university.
library;

// LOCAL FIRST, AND THAT IS STILL TRUE. The app talks to the panel over the
// household's own Wi-Fi whenever it can, with nothing in between - which is
// what keeps the promise in manual section 18, where a cloud dashboard was
// rejected for adding accounts, servers and a subscription-shaped dependency.
// The relay added later does not replace that path; it is tried only after the
// direct one has failed, and it is abandoned the moment the direct one works
// again. Every alert still goes out by Telegram and by SMS without this app
// existing at all.
import 'package:flutter/foundation.dart' show visibleForTesting;
import 'package:flutter/painting.dart' show Color;

import 'theme.dart';

/// How the panel is being reached.
///
/// TWO ROUTES TO THE SAME PANEL, AND THEY ARE NOT EQUAL. Direct is the real
/// one: instant, private, no internet involved, nothing between the phone and
/// the panel but the household's own Wi-Fi. The relay exists only because a
/// phone in another country cannot use it, and it is worse in every way that
/// matters - slower, dependent on a third party's broker, and carrying
/// readings across somebody else's machine.
///
/// The app always tries direct first, every time, and goes back to it the
/// moment the phone is in range again. This enum is carried all the way to the
/// screen rather than kept as a private flag because the household must be
/// able to see WHICH of the two they are looking at. A reading that is thirty
/// seconds old is not wrong, but showing it as though it were live would be.
enum Link {
  /// On the same network as the panel: its own Wi-Fi, or the household's.
  /// Live, direct, and needs no internet at all.
  local,

  /// Through the relay, from anywhere. The panel publishes its status to a
  /// broker every thirty seconds and the phone subscribes, so what is on
  /// screen is up to about half a minute behind the house.
  remote,

  /// Not answering.
  offline,
}

extension LinkLabel on Link {
  String get label => switch (this) {
        Link.local => 'Talking to the panel directly, over its own Wi-Fi',
        Link.remote => 'Connected remotely, through the internet relay',
        Link.offline => 'Cannot reach the panel',
      };

  /// The short form, for a chip or a status line.
  String get short => switch (this) {
        Link.local => 'Connected',
        Link.remote => 'Remote',
        Link.offline => 'Offline',
      };

  /// True for the route that costs nothing and hides nothing.
  bool get isDirect => this == Link.local;
}

/// One remote unit: the ceiling radar today, a portable help button later.
class ModuleInfo {
  const ModuleInfo({
    required this.name,
    required this.role,
    required this.online,
    required this.lastHeard,
    required this.detail,
    this.paired = true,
    this.id = 0,
    this.radar = false,
    this.radarOk = false,
    this.packetsLost = 0,
  });

  final String name;
  final String role;
  final bool online;
  final String lastHeard;
  final String detail;

  /// False for a unit that is planned but not yet paired. It still appears in
  /// the list, greyed, so the household can see what the system expects.
  final bool paired;

  /// The panel's own number for this unit, used to rename or forget it.
  final int id;

  /// Whether this unit has a radar at all, and whether it is healthy, and how
  /// many of its packets went missing. The module card used to print "Healthy"
  /// and "0 packets lost" unconditionally, which is the one thing a health
  /// display must never do.
  final bool radar;
  final bool radarOk;
  final int packetsLost;

  /// One remote unit as the panel reports it.
  ///
  /// The panel does not send a sentence describing what the unit is, because
  /// the protocol has no field for it and inventing one would be a guess. What
  /// it does send is `radar`, which is only true for a unit that has actually
  /// reported presence state at least once. The wording is chosen here, from
  /// that evidence - so the portable help button, when it exists, will describe
  /// itself correctly without a firmware change.
  factory ModuleInfo.fromJson(Map<String, dynamic> j) {
    final online = j['online'] == true;
    final radar = j['radar'] == true;
    final lost = (j['lost'] as num?)?.toInt() ?? 0;
    final radarOk = j['radar_ok'] == true;

    final health = !online
        ? 'No contact'
        : radar
            ? (radarOk ? 'Radar healthy' : 'Radar FAULT')
            : 'Reporting';

    return ModuleInfo(
      name: (j['name'] as String?)?.trim().isNotEmpty == true
          ? j['name'] as String
          : 'Unit ${j['id']}',
      role: radar
          ? '60 GHz radar · fall and presence'
          : 'Remote unit',
      online: online,
      lastHeard: _ago((j['last_seen_s'] as num?)?.toInt()),
      detail: '$health · $lost packet${lost == 1 ? '' : 's'} lost',
      id: (j['id'] as num?)?.toInt() ?? 0,
      radar: radar,
      radarOk: radarOk,
      packetsLost: lost,
    );
  }
}

/// "4 s ago", "3 min ago". Shared by the module list and the hero card so the
/// two never word the same idea differently.
///
/// The panel sends -1 for "no movement has been recorded since this boot",
/// which is not the same as zero seconds ago and must not be shown as "just
/// now" - that would be the app inventing a sign of life nobody observed.
String _ago(int? seconds) {
  if (seconds == null || seconds < 0) return 'not yet';
  if (seconds < 5) return 'just now';
  if (seconds < 60) return '$seconds seconds ago';
  final m = seconds ~/ 60;
  if (m < 60) return '$m minute${m == 1 ? '' : 's'} ago';
  final h = m ~/ 60;
  return '$h hour${h == 1 ? '' : 's'} ago';
}

/// Everything the four screens render.
class PanelState {
  const PanelState({
    required this.siteName,
    required this.personName,
    required this.link,
    required this.alarmActive,
    required this.alarmTitle,
    required this.alarmDetail,
    this.alarmResendOn = false,
    this.alarmId = 0,
    this.alarmRepeats = 0,
    this.alarmResendOf = 4,
    required this.present,
    required this.moving,
    required this.lastMovement,
    required this.stillMinutes,
    required this.checkInMinutes,
    required this.panelOnline,
    required this.temperatureC,
    required this.humidity,
    required this.heatIndexC,
    required this.mainsPresent,
    required this.applianceAmps,
    required this.doorOpen,
    required this.healthyCount,
    required this.fittedCount,
    required this.modelFitted,
    required this.modules,
    this.staleMs = 0,
    this.applianceFloor = defaultApplianceFloor,
    this.applianceHourMin = const [],
    this.applianceNowHour = -1,
    this.applianceSinceMin = -1,
    this.wifiRssi = 0,
    this.uptimeSeconds = 0,
    this.panelTime = '',
    this.panelDate = '',
    this.logReady = true,
    this.logRows = 0,
    this.checkInsAsked = 0,
    this.checkInsAnswered = 0,
    this.watch = 'idle',
    this.alarmLevel = 3,
    this.personPhone = '',
    this.appClients = 0,
    this.apEnabled = false,
    this.apName = '',
    this.apIp = '',
    this.apClients = 0,
    this.apMaxClients = 0,
    this.keySet = false,
    this.wifiIp = '',
    this.model = ModelInfo.none,
    this.temperatureRawC = double.nan,
    this.temperatureOffsetC = 0,
  });

  /// The panel as it described itself, straight from `GET /api/status`.
  ///
  /// EVERY FIELD IS DEFENDED. A panel running older firmware, or one that has
  /// no BME280 fitted and therefore sends no humidity, must give a home screen
  /// with a gap in it - not a crash. That is why nothing here uses `!` and
  /// every number has a fallback.
  ///
  /// [extraStaleMs] is added to the panel's own `stale_ms`, and exists for one
  /// reason. Over the relay the panel's snapshot is perfectly fresh AT THE
  /// MOMENT IT WAS PUBLISHED - `stale_ms` a few hundred milliseconds, exactly
  /// as it is on the direct path. But the message then sat at a broker for up
  /// to half a minute before this phone read it, and the home screen's
  /// freshness line would have cheerfully reported "last reading 0.4 sec ago"
  /// for something half a minute old. The age of the MESSAGE is added here so
  /// that one number means one thing on both routes: how far behind the house
  /// this screen is.
  factory PanelState.fromJson(Map<String, dynamic> j,
      {required Link link, int extraStaleMs = 0}) {
    Map<String, dynamic> sub(String k) =>
        (j[k] as Map<String, dynamic>?) ?? const {};

    final who = sub('person_state');
    final env = sub('env');
    final alarm = sub('alarm');
    final health = sub('health');
    final log = sub('log');
    final checkIns = sub('checkins');
    final moved = (who['last_movement_s'] as num?)?.toInt() ?? -1;

    return PanelState(
      siteName: (j['site'] as String?) ?? 'Home',
      personName: (j['person'] as String?) ?? 'the resident',
      link: link,
      alarmActive: alarm['active'] == true,
      alarmTitle: (alarm['title'] as String?) ?? 'Alert',
      alarmDetail: (alarm['detail'] as String?) ?? '',
      alarmResendOn: alarm['resend_on'] == true,
      alarmId: (alarm['id'] as num?)?.toInt() ?? 0,
      alarmRepeats: (alarm['repeats'] as num?)?.toInt() ?? 0,
      alarmResendOf: (alarm['resend_of'] as num?)?.toInt() ?? 4,
      present: who['present'] == true,
      moving: who['moving'] == true,
      lastMovement: _ago(moved),
      // Negative means nothing has been seen since the panel booted. Zero
      // minutes of stillness would be a lie in the other direction, so the
      // screen is given the honest zero and the wording carries the caveat.
      stillMinutes: moved < 0 ? 0 : moved ~/ 60,
      checkInMinutes: (who['check_in_min'] as num?)?.toInt() ?? 120,
      panelOnline: true, // it just answered; that is the whole proof
      temperatureC: (env['temp_c'] as num?)?.toDouble() ?? double.nan,
      humidity: (env['humidity'] as num?)?.toDouble() ?? double.nan,
      heatIndexC: (env['heat_index_c'] as num?)?.toDouble() ?? double.nan,
      mainsPresent: sub('mains')['present'] != false,
      applianceAmps: (sub('appliance')['amps'] as num?)?.toDouble() ?? 0,
      // The floor travels with the reading, so changing ac.min_amps on the
      // panel changes what the app calls "Idle" without a new release.
      applianceFloor: (sub('appliance')['floor_a'] as num?)?.toDouble() ??
          defaultApplianceFloor,
      applianceHourMin: [
        for (final v in (sub('appliance')['hour_min'] as List?) ?? const [])
          (v as num).toInt()
      ],
      applianceNowHour: (sub('appliance')['now_hour'] as num?)?.toInt() ?? -1,
      applianceSinceMin:
          (sub('appliance')['since_min'] as num?)?.toInt() ?? -1,
      doorOpen: sub('door')['open'] == true,
      healthyCount: (health['ok'] as num?)?.toInt() ?? 0,
      fittedCount: (health['fitted'] as num?)?.toInt() ?? 0,
      modelFitted: health['model_fitted'] == true,
      modules: ((j['modules'] as List?) ?? const [])
          .whereType<Map<String, dynamic>>()
          .map(ModuleInfo.fromJson)
          .toList(),
      staleMs: ((j['stale_ms'] as num?)?.toInt() ?? 0) + extraStaleMs,
      wifiRssi: (sub('wifi')['rssi'] as num?)?.toInt() ?? 0,
      uptimeSeconds: (j['uptime_s'] as num?)?.toInt() ?? 0,
      panelTime: (j['time'] as String?) ?? '',
      panelDate: (j['date'] as String?) ?? '',
      logReady: log['ready'] != false,
      logRows: (log['rows'] as num?)?.toInt() ?? 0,
      checkInsAsked: (checkIns['asked'] as num?)?.toInt() ?? 0,
      checkInsAnswered: (checkIns['answered'] as num?)?.toInt() ?? 0,
      watch: (who['watch'] as String?) ?? 'idle',
      alarmLevel: (alarm['level'] as num?)?.toInt() ?? 3,
      personPhone: (j['person_phone'] as String?) ?? '',
      appClients: (j['clients'] as num?)?.toInt() ?? 0,
      apEnabled: sub('ap')['enabled'] == true,
      apName: (sub('ap')['name'] as String?) ?? '',
      apIp: (sub('ap')['ip'] as String?) ?? '',
      apClients: (sub('ap')['clients'] as num?)?.toInt() ?? 0,
      apMaxClients: (sub('ap')['max_clients'] as num?)?.toInt() ?? 0,
      keySet: sub('security')['key_set'] == true,
      wifiIp: (sub('wifi')['ip'] as String?) ?? '',
      model: ModelInfo.fromJson(j['model']),
      temperatureRawC:
          (env['temp_raw_c'] as num?)?.toDouble() ?? double.nan,
      temperatureOffsetC: (env['offset_c'] as num?)?.toDouble() ?? 0,
    );
  }

  /// What the panel's sensor itself reads, before its correction, and the
  /// correction (env.temp_offset_tenths / 10). The sensor sits in the panel's
  /// box and reads warm; [temperatureC] is the corrected room temperature.
  final double temperatureRawC;
  final double temperatureOffsetC;

  /// The anomaly model: scores, learning, demo mode, the warning.
  final ModelInfo model;

  final String siteName;
  final String personName;
  final Link link;

  final bool alarmActive;
  final String alarmTitle;
  final String alarmDetail;

  /// Whether the household has resends on (alerts.resend), and how many -
  /// so the alarm screen says what the panel is actually doing.
  final bool alarmResendOn;

  /// Which alarm this is, and how many resends of it have gone out. Together
  /// they tell a NEW alarm, or a resend, from the same alarm seen again.
  final int alarmId;
  final int alarmRepeats;

  /// A new value whenever an alarm starts or is resent.
  String get alarmKey => alarmActive ? '$alarmId:$alarmRepeats' : '';
  final int alarmResendOf;

  final bool present;
  final bool moving;
  final String lastMovement;
  final int stillMinutes;
  final int checkInMinutes;
  final bool panelOnline;

  final double temperatureC;
  final double humidity;
  final double heatIndexC;

  final bool mainsPresent;

  /// Amperes through the monitored appliance circuit.
  ///
  /// Read it through [applianceLabel], never directly. See the note there.
  final double applianceAmps;

  final bool doorOpen;

  final int healthyCount;
  final int fittedCount;
  final bool modelFitted;

  final List<ModuleInfo> modules;

  /// How far behind the house this screen is, in milliseconds.
  ///
  /// ON THE DIRECT PATH this is the panel's own figure: it builds its status
  /// once a second and serves that, so it is normally a few hundred
  /// milliseconds. It is carried all the way to the screen rather than
  /// discarded because a number that stops moving is the only warning the app
  /// would ever get that the panel is up, answering, and no longer looking at
  /// the house.
  ///
  /// ON THE RELAY the age of the message is added to it, so the figure keeps
  /// meaning the same thing rather than reporting the panel's freshness and
  /// silently omitting the half minute the message spent getting here.
  final int staleMs;

  /// Signal strength at the panel, in dBm. Negative; closer to zero is better.
  final int wifiRssi;

  final int uptimeSeconds;

  /// The panel's own clock, as it formats it. Shown rather than the phone's
  /// time so that a drifting DS3231 is visible instead of hidden.
  final String panelTime;

  /// Today's date as the PANEL counts it, "2026-09-24" - or "noclock" before
  /// its clock is set, or empty from firmware too old to send it.
  ///
  /// The panel's, not the phone's, because a user may read today's readings
  /// and no other day, and "today" is the panel's to decide. A relative in
  /// another time zone would otherwise ask for a day the panel does not
  /// consider today - late evening in Dubai is already tomorrow at home.
  final String panelDate;

  /// The panel's own Wi-Fi, for reaching it with no router in the house.
  final bool apEnabled;
  final String apName;
  final String apIp;

  /// Phones joined to the panel's own access point right now. This is the one
  /// figure that proves the direct path works, because it can only be non-zero
  /// if something actually associated.
  final int apClients;

  /// How many the access point will accept. Shown next to the count, because a
  /// count on its own does not tell anybody whether the next person can join.
  /// Zero means a panel too old to report it.
  final int apMaxClients;

  /// Whether api.key is set on the panel.
  ///
  /// It doubles as whether the panel will answer at all from outside the house:
  /// with no key, a request from beyond the local network is refused rather
  /// than served, so a forwarded port cannot quietly publish the resident's
  /// movements.
  final bool keySet;

  /// The panel's address on the household network.
  final String wifiIp;

  /// Phones that have asked the panel for something in the last 90 seconds.
  ///
  /// NOT the access point's station count, which is what the settings screen
  /// used to show and which is zero for a phone that reached the panel across
  /// the household network - so somebody plainly connected was told "0 of 8
  /// phones". This counts what the household meant: phones using the app.
  final int appClients;

  /// The resident's own number, for the Call now button on an alert. Empty
  /// until somebody sets it, and the button says so rather than dialling air.
  final String personPhone;

  /// How serious the live alert is: 1 notice, 2 warning, 3 emergency.
  ///
  /// The SEVERITY, not the cause. The panel does not carry a cause code, and
  /// the alarm screen used to print "POSSIBLE FALL" over every alert including
  /// one raised by a pressed help button - a sensor inference stated over a
  /// certainty. The title says what happened; this says how loudly to say it.
  final int alarmLevel;

  /// The band across the top of the alarm screen.
  String get alarmBand => switch (alarmLevel) {
        1 => 'NOTICE',
        2 => 'WARNING',
        _ => 'EMERGENCY',
      };

  /// Where the inactivity ladder has got to: `idle`, `asked` or `alerted`.
  ///
  /// Taken from the panel's own state machine rather than re-derived from the
  /// stillness counter. Two things that should agree are better read from one
  /// source than computed twice, and the panel is the one that decides.
  final String watch;

  final bool logReady;
  final int logRows;
  final int checkInsAsked;
  final int checkInsAnswered;

  /// The threshold below which a current reading is noise rather than an
  /// appliance. Sent by the panel as `ac.min_amps`; this is only the value
  /// used when talking to a mock or to firmware too old to send it.
  static const double defaultApplianceFloor = 0.5;

  /// The live floor, as this panel reports it.
  final double applianceFloor;

  /// What to show for the appliance circuit.
  ///
  /// BELOW THE FLOOR, SHOW NO NUMBER AT ALL.
  /// An idle input drifts around 0.03 A of pure sensor noise. Printing that
  /// invites the obvious question - "why does it read 0.03 A when nothing is
  /// on?" - and the honest answer, that it is noise, makes the reading look
  /// untrustworthy when it is not. The panel itself only calls the circuit "in
  /// use" at or above half an amp, because no cooking appliance draws less.
  /// The app says the same thing, and says it the same way.
  String get applianceLabel => applianceAmps >= applianceFloor
      ? '${applianceAmps.toStringAsFixed(1)} A'
      : 'Idle';

  bool get applianceInUse => applianceAmps >= applianceFloor;

  /// Minutes the appliance was in use in each hour of the clock, 0-23 - the
  /// panel's own figures, the same ones Telegram's "Appliance use" prints.
  /// A ROLLING day: hours after [applianceNowHour] are yesterday's. Empty
  /// from a panel older than the field. Counted in the panel's memory, so a
  /// restart of the panel starts them from zero.
  final List<int> applianceHourMin;

  /// The hour of the panel's clock now, or -1 before its clock is set.
  final int applianceNowHour;

  /// Minutes since the appliance last ran; -1 if not since the panel started.
  final int applianceSinceMin;

  /// The heat index bands are PAGASA's own advisory thresholds, so the system
  /// speaks the same language as the national weather service.
  bool get heatWarning => hasHeatIndex && heatIndexC >= 32;

  int get onlineModules => modules.where((m) => m.paired && m.online).length;
  int get pairedModules => modules.where((m) => m.paired).length;

  /// The panel has spoken and is waiting to hear something back.
  bool get checkInPending => watch == 'asked';

  /// The check-in went unanswered and the family has been told.
  bool get escalated => watch == 'alerted';

  /// Small copies, for the tests that exercise [overallStatus].
  ///
  /// Kept here rather than in the test file so that a test reads as a
  /// statement about behaviour instead of forty lines of constructor.
  @visibleForTesting
  PanelState copyHeat(double index) => _copy(heatIndexC: index);
  @visibleForTesting
  PanelState copyMains(bool present) => _copy(mainsPresent: present);
  @visibleForTesting
  PanelState copyAlarm() => _copy(alarmActive: true);
  @visibleForTesting
  PanelState copySilentModule() => _copy(
        modules: modules
            .map((m) => ModuleInfo(
                  name: m.name,
                  role: m.role,
                  online: false,
                  lastHeard: m.lastHeard,
                  detail: m.detail,
                  paired: m.paired,
                  id: m.id,
                ))
            .toList(),
      );

  PanelState _copy({
    double? heatIndexC,
    bool? mainsPresent,
    bool? alarmActive,
    List<ModuleInfo>? modules,
  }) =>
      PanelState(
        siteName: siteName,
        personName: personName,
        link: link,
        alarmActive: alarmActive ?? this.alarmActive,
        alarmTitle: alarmTitle,
        alarmDetail: alarmDetail,
        alarmResendOn: alarmResendOn,
        alarmId: alarmId,
        alarmRepeats: alarmRepeats,
        alarmResendOf: alarmResendOf,
        present: present,
        moving: moving,
        lastMovement: lastMovement,
        stillMinutes: stillMinutes,
        checkInMinutes: checkInMinutes,
        panelOnline: panelOnline,
        temperatureC: temperatureC,
        humidity: humidity,
        heatIndexC: heatIndexC ?? this.heatIndexC,
        mainsPresent: mainsPresent ?? this.mainsPresent,
        applianceAmps: applianceAmps,
        applianceFloor: applianceFloor,
        applianceHourMin: applianceHourMin,
        applianceNowHour: applianceNowHour,
        applianceSinceMin: applianceSinceMin,
        doorOpen: doorOpen,
        healthyCount: healthyCount,
        fittedCount: fittedCount,
        modelFitted: modelFitted,
        modules: modules ?? this.modules,
        watch: watch,
        model: model,
      );

  /// The one-line verdict shown beside the app's title.
  ///
  /// THIS USED TO SAY "All is well" WHENEVER THE INACTIVITY LADDER WAS IDLE,
  /// which meant it said it during a level-2 heat warning, during a power cut,
  /// and with a ceiling node that had stopped reporting. A summary that can be
  /// wrong about the thing it summarises is worse than no summary: it is the
  /// system failing quietly, which is the one behaviour this project set out
  /// to make impossible.
  ///
  /// The order below is the order a caregiver would want to be told, and the
  /// first match wins. Note that a silent module outranks a heat warning: a
  /// missing sensor is a hole in the monitoring itself, and a hole is worse
  /// than a condition the system can still see.
  PanelStatus get overallStatus {
    if (alarmActive) return PanelStatus.alarm('Emergency');
    if (escalated) return PanelStatus.alarm('Family told');
    if (pairedModules > 0 && !allModulesReporting) {
      return PanelStatus.alarm('Module silent');
    }
    if (checkInPending) return PanelStatus.warn('Checking in');
    if (!mainsPresent) return PanelStatus.warn('On battery');
    if (heatWarning) return PanelStatus.warn('Heat warning');
    if (model.warningActive) return PanelStatus.warn('Unusual routine');
    if (fittedCount > 0 && healthyCount < fittedCount) {
      return PanelStatus.warn('Check system');
    }
    return PanelStatus.calm('All is well');
  }

  /// EVERYTHING that needs attention right now, most serious first - the
  /// Home screen's alarm box. Empty means all is well.
  ///
  /// Unlike [overallStatus], which names only the single worst thing, this
  /// lists them all: a family member opening the app during a power cut on a
  /// hot afternoon should see both, not whichever happened to rank higher.
  ///
  /// THE THREE LEVELS ARE THE PANEL'S OWN, so the app never disagrees with
  /// the messages the family receives:
  ///   emergency - a live level-3 alarm (fall, help button, escalated
  ///               check-in, dangerous heat); goes on repeating until answered
  ///   alarm     - level 2: the family has been, or is being, told
  ///   warning   - worth knowing; nobody has been alerted
  List<Condition> get conditions {
    final out = <Condition>[];
    if (alarmActive) {
      out.add(Condition(Severity.emergency,
          alarmTitle.isEmpty ? 'Emergency' : alarmTitle,
          'Live now and not yet acknowledged.'));
    }
    if (escalated) {
      out.add(const Condition(Severity.alarm, 'Family told',
          'A check-in went unanswered and the family has been alerted.'));
    }
    if (pairedModules > 0 && !allModulesReporting) {
      out.add(const Condition(Severity.alarm, 'Ceiling unit not reporting',
          'Falls cannot be detected until it reports again.'));
    }
    if (!mainsPresent) {
      out.add(const Condition(Severity.alarm, 'Mains power off',
          'The panel is running on its battery.'));
    }
    if (hasHeatIndex && heatIndexC >= 36) {
      out.add(Condition(Severity.alarm, 'High heat index',
          'Feels like ${heatIndexC.toStringAsFixed(1)} °C - keep them cool '
              'and give water.'));
    } else if (heatWarning) {
      out.add(Condition(Severity.warning, 'Heat warning',
          'Feels like ${heatIndexC.toStringAsFixed(1)} °C.'));
    }
    // The model's level-2 warning: the family has been told by Telegram and
    // SMS, so it is an alarm-level condition (orange), never an emergency.
    if (model.warningActive) {
      out.add(Condition(
          Severity.alarm,
          model.warningDemo ? 'Unusual routine (demo)' : 'Unusual routine',
          '${model.warningReason.isEmpty ? 'Unlike the usual day' : _cap(model.warningReason)}. '
              'Not an emergency - a phone call to check is enough.'));
    }
    if (checkInPending) {
      out.add(const Condition(Severity.warning, 'Checking in',
          'The panel is asking the resident if they are all right.'));
    }
    if (fittedCount > 0 && healthyCount < fittedCount) {
      out.add(Condition(Severity.warning, 'Check system',
          '${fittedCount - healthyCount} of $fittedCount components need '
              'attention.'));
    }
    return out;
  }

  /// True when every paired unit is reporting. The home screen used to state
  /// this as a fact; with real data it is a question.
  bool get allModulesReporting =>
      pairedModules > 0 && onlineModules == pairedModules;

  /// A BME280 that is not fitted sends no humidity at all, and the panel is
  /// deliberately built to run without one. These say whether there is a
  /// reading to show, so the card can show a dash instead of "NaN".
  bool get hasHumidity => !humidity.isNaN;
  bool get hasTemperature => !temperatureC.isNaN;
  bool get hasHeatIndex => !heatIndexC.isNaN;
}


/// One finished hour as the model judged it: the three readings, what that
/// hour usually shows, how far off each was, and the score.
class ModelHour {
  const ModelHour({
    required this.hour,
    required this.score,
    required this.verdict,
    required this.raw,
    required this.usual,
    required this.z,
  });

  static ModelHour? fromJson(Object? o) {
    if (o is! Map<String, dynamic>) return null;
    List<double> nums(String k) => [
          for (final v in (o[k] as List?) ?? const []) (v as num).toDouble()
        ];
    return ModelHour(
      hour: (o['hour'] as num?)?.toInt() ?? 0,
      score: (o['score'] as num?)?.toDouble() ?? 0,
      verdict: (o['verdict'] as String?) ?? 'normal',
      raw: nums('raw'),
      usual: nums('usual'),
      z: nums('z'),
    );
  }

  final int hour;
  final double score;

  /// normal, notice, warning or critical - the panel's word, not the app's.
  final String verdict;

  /// Movement per hour, longest stillness in minutes, cooking in amp-minutes.
  final List<double> raw;
  final List<double> usual;

  /// How many spreads from the usual: the model's actual input.
  final List<double> z;
}

/// The anomaly model, as the panel reports it in its status (`model`).
///
/// Everything the Insights screen draws comes from here, and nothing is made
/// up in the app: an hour the panel has not scored is null and is drawn as a
/// gap, never as a zero.
class ModelInfo {
  const ModelInfo({
    this.reported = false,
    this.parityOk = false,
    this.trainerOk = false,
    this.fromPanel = false,
    this.learning = false,
    this.learnedDays = 0,
    this.warmupDays = 14,
    this.live = false,
    this.hourNow = -1,
    this.lines = const [0.577, 0.586, 0.736],
    this.today = const [],
    this.last,
    this.warningActive = false,
    this.warningDemo = false,
    this.warningHour = -1,
    this.warningReason = '',
    this.demoOn = false,
    this.demoHourSeconds = 120,
    this.demoStart = 6,
    this.demoHour = 0,
    this.demoMinute = 0,
    this.demoToday = const [],
    this.demoLast,
  });

  static const none = ModelInfo();

  factory ModelInfo.fromJson(Object? o) {
    if (o is! Map<String, dynamic>) return none;
    List<double?> day(Object? a) => [
          for (final v in (a as List?) ?? const []) (v as num?)?.toDouble()
        ];
    final w = (o['warning'] as Map<String, dynamic>?) ?? const {};
    final d = (o['demo'] as Map<String, dynamic>?) ?? const {};
    return ModelInfo(
      reported: true,
      parityOk: o['parity_ok'] == true,
      trainerOk: o['trainer_ok'] == true,
      fromPanel: o['source'] == 'panel',
      learning: o['learning'] == true,
      learnedDays: (o['learned_days'] as num?)?.toInt() ?? 0,
      warmupDays: (o['warmup_days'] as num?)?.toInt() ?? 14,
      live: o['live'] == true,
      hourNow: (o['hour_now'] as num?)?.toInt() ?? -1,
      lines: [
        for (final v in (o['lines'] as List?) ?? const [0.577, 0.586, 0.736])
          (v as num).toDouble()
      ],
      today: day(o['today']),
      last: ModelHour.fromJson(o['last']),
      warningActive: w['active'] == true,
      warningDemo: w['demo'] == true,
      warningHour: (w['hour'] as num?)?.toInt() ?? -1,
      warningReason: (w['reason'] as String?) ?? '',
      demoOn: d['on'] == true,
      demoHourSeconds: (d['hour_s'] as num?)?.toInt() ?? 120,
      demoStart: (d['start'] as num?)?.toInt() ?? 6,
      demoHour: (d['hour'] as num?)?.toInt() ?? 0,
      demoMinute: (d['minute'] as num?)?.toInt() ?? 0,
      demoToday: day(d['today']),
      demoLast: ModelHour.fromJson(d['last']),
    );
  }

  /// False for a panel too old to send the section at all.
  final bool reported;

  /// The start-up proofs: the panel runs the PC's model exactly, and its own
  /// trainer grows exactly the forest the PC would.
  final bool parityOk;
  final bool trainerOk;

  /// True once the panel scores with a forest it grew itself.
  final bool fromPanel;
  final bool learning;
  final int learnedDays;
  final int warmupDays;

  /// Warm-up over: the model's warnings are sent.
  final bool live;
  final int hourNow;

  /// notice, warning, critical - the lines in force (the demo's in a demo).
  final List<double> lines;

  /// Today's 24 scores, null where the hour is not scored or not reached.
  final List<double?> today;
  final ModelHour? last;

  final bool warningActive;
  final bool warningDemo;
  final int warningHour;
  final String warningReason;

  final bool demoOn;
  final int demoHourSeconds;
  final int demoStart;
  final int demoHour;
  final int demoMinute;
  final List<double?> demoToday;
  final ModelHour? demoLast;

  /// What the screen should draw: the demo while one runs, else the real day.
  List<double?> get shownDay => demoOn ? demoToday : today;
  ModelHour? get shownLast => demoOn ? demoLast : last;

  double get notice => lines.isNotEmpty ? lines[0] : 0.577;
  double get warning => lines.length > 1 ? lines[1] : 0.586;
  double get critical => lines.length > 2 ? lines[2] : 0.736;

  /// normal / notice / warning / critical for a score, by the lines in force.
  String verdictOf(double s) => s >= critical
      ? 'critical'
      : s >= warning
          ? 'warning'
          : s >= notice
              ? 'notice'
              : 'normal';

  /// In warm-up: learning is on and the panel has not yet learned enough days.
  bool get warmingUp => learning && learnedDays < warmupDays;
}

String _cap(String s) => s.isEmpty ? s : s[0].toUpperCase() + s.substring(1);

/// How serious one [Condition] is - the panel's own three alert levels.
enum Severity { emergency, alarm, warning }

/// One thing on the Home screen's alarm box.
class Condition {
  const Condition(this.severity, this.title, this.detail);
  final Severity severity;
  final String title;
  final String detail;
}

/// The chip beside the app's title: a word, and the colours to say it in.
class PanelStatus {
  const PanelStatus(this.label, this.color, this.background, this.calm);

  const PanelStatus.calm(String label)
      : this(label, LsColors.calmText, LsColors.calmBg, true);
  const PanelStatus.warn(String label)
      : this(label, LsColors.asking, LsColors.askingBg, false);
  const PanelStatus.alarm(String label)
      : this(label, LsColors.alarm, LsColors.alarmSoft, false);

  final String label;
  final Color color;
  final Color background;

  /// True only for "All is well". Everything else deserves the eye.
  final bool calm;
}

/// One day that the card has readings for.
class LogDay {
  const LogDay(this.date, this.bytes, this.empty);

  factory LogDay.fromJson(Map<String, dynamic> j) => LogDay(
        (j['date'] as String?) ?? '',
        (j['bytes'] as num?)?.toInt() ?? 0,
        j['empty'] == true,
      );

  final String date;
  final int bytes;

  /// True when the file holds only its header row. The export is left disabled
  /// for these rather than handing somebody an empty spreadsheet.
  final bool empty;

  /// Roughly how many readings, from the file size. Stated as an approximation
  /// because it is one: counting them exactly would mean the panel reading the
  /// whole file to answer a question about a menu.
  int get approxRows => bytes < 120 ? 0 : ((bytes - 110) / 115).round();
}

/// A day's readings, parsed.
///
/// Held as rows of strings rather than typed objects. The panel writes
/// eighteen columns and the screen shows all of them; naming each one in Dart
/// would mean changing two files every time the firmware logs something new,
/// and the table does not need to understand a column to display it.
class LogData {
  const LogData({
    required this.date,
    required this.columns,
    required this.rows,
    required this.truncated,
  });

  final String date;
  final List<String> columns;
  final List<List<String>> rows;

  /// True when the day was larger than the app was willing to hold. Said out
  /// loud on screen; the export still covers the whole file.
  final bool truncated;

  int _col(String name) => columns.indexOf(name);

  double? _numAt(List<String> row, int col) {
    if (col < 0 || col >= row.length) return null;
    return double.tryParse(row[col]);
  }

  /// The hour of day for a row, from the panel's own `hour` column rather than
  /// from its timestamp - the panel already did the timezone arithmetic and
  /// doing it again here is a chance to do it differently.
  int? hourOf(List<String> row) {
    final v = _numAt(row, _col('hour'));
    return v?.round();
  }

  /// Minutes the appliance was in use in each hour, worked out from the
  /// record - for a day the panel no longer holds in memory.
  ///
  /// FROM THE GATEWAY'S OWN SNAPSHOT ROWS ONLY (`event` = `gateway`): one per
  /// `logging.snapshot_seconds`, each carrying the appliance current at that
  /// moment. Event rows are left out because they bunch around activity and
  /// would count a busy minute several times.
  ///
  /// THE SPACING IS MEASURED, NOT ASSUMED - the median gap between snapshot
  /// rows - because the interval is a setting (60 s normally, 20 s during a
  /// compressed collection run). Each row that saw at least [floor] amperes
  /// counts one interval of use in its hour, capped at the full hour.
  ///
  /// Coarser than the panel's own count, which samples every 3 s, so the two
  /// can differ by a minute or so; the chart says which one it is showing.
  List<(int, int)> applianceMinutesByHour(double floor) {
    final ev = _col('event');
    final amps = _col('amps');
    final ts = _col('ts');
    if (ev < 0 || amps < 0) return const [];
    final snaps = <(int?, int, double)>[]; // (timestamp, hour, amperes)
    for (final r in rows) {
      if (ev >= r.length || r[ev] != 'gateway') continue;
      final h = hourOf(r);
      final a = _numAt(r, amps);
      if (h == null || a == null || h < 0 || h > 23) continue;
      snaps.add((_numAt(r, ts)?.toInt(), h, a));
    }
    if (snaps.isEmpty) return const [];

    final gaps = <int>[];
    for (var i = 1; i < snaps.length; i++) {
      final a = snaps[i - 1].$1, b = snaps[i].$1;
      if (a != null && b != null && b > a) gaps.add(b - a);
    }
    gaps.sort();
    final step = gaps.isEmpty ? 60 : gaps[gaps.length ~/ 2].clamp(10, 300);

    final seconds = <int, int>{};
    for (final (_, h, a) in snaps) {
      seconds[h] = (seconds[h] ?? 0) + (a >= floor ? step : 0);
    }
    final hours = seconds.keys.toList()..sort();
    return [
      for (final h in hours) (h, (seconds[h]! / 60).round().clamp(0, 60))
    ];
  }

  /// The highest value of [column] in each hour that has readings.
  List<(int, double)> hourlyMax(String column, {bool nodesOnly = false}) =>
      _hourly(column, keepHigher: true, nodesOnly: nodesOnly);

  /// The mean of [column] in each hour.
  ///
  /// THE MEAN, FOR MOVEMENT TOO, and that took looking at the data to settle.
  /// The obvious choice is the maximum - an hour with one burst and
  /// fifty-nine minutes of stillness is an hour somebody moved. But the radar
  /// reports 100 during any real movement, so on a real day the maximum was
  /// 100 in eight hours out of nine and the chart had two states: tall, and
  /// nothing. The mean of the same day runs 1.5, 10.7, 6.3, 3.9, 7.9, 8.2,
  /// 9.3, 3.0 - which is the shape of somebody's afternoon.
  List<(int, double)> hourlyMean(String column, {bool nodesOnly = false}) =>
      _hourly(column, keepHigher: false, nodesOnly: nodesOnly);

  /// Rows from a remote module rather than the gateway's own.
  ///
  /// The gateway has no radar, so it writes zero in the intensity column on
  /// every one of its rows. Averaging those in would drag every hour towards
  /// zero in proportion to how often the gateway happened to write.
  bool _isNodeRow(List<String> r) {
    final n = _col('node');
    if (n < 0 || n >= r.length) return true;
    return r[n] != '0';
  }

  List<(int, double)> _hourly(String column,
      {required bool keepHigher, bool nodesOnly = false}) {
    final col = _col(column);
    if (col < 0) return const [];
    final sums = <int, double>{};
    final counts = <int, int>{};
    for (final r in rows) {
      if (nodesOnly && !_isNodeRow(r)) continue;
      final h = hourOf(r);
      final v = _numAt(r, col);
      if (h == null || v == null || h < 0 || h > 23) continue;
      if (keepHigher) {
        sums[h] = (sums[h] == null || v > sums[h]!) ? v : sums[h]!;
        counts[h] = 1;
      } else {
        sums[h] = (sums[h] ?? 0) + v;
        counts[h] = (counts[h] ?? 0) + 1;
      }
    }
    final hours = sums.keys.toList()..sort();
    return [for (final h in hours) (h, sums[h]! / (keepHigher ? 1 : counts[h]!))];
  }
}

/// One component, as the panel's own health register describes it.
///
/// [code] is the panel's own StState value, kept beside the word so the app
/// colours from the number and reads from the word. If the wording ever
/// changes, the colours do not silently follow it somewhere wrong.
///
/// This is the honest half of the system rendered as data: "18 of 19" is a
/// number, and this says WHICH one, what it is, where it is wired, and what it
/// last reported.
class ComponentInfo {
  const ComponentInfo({
    required this.name,
    required this.where,
    required this.state,
    required this.code,
    this.detail = '',
  });

  factory ComponentInfo.fromJson(Map<String, dynamic> j) => ComponentInfo(
        name: (j['name'] as String?) ?? '?',
        where: (j['where'] as String?) ?? '',
        state: (j['state'] as String?) ?? 'unknown',
        code: (j['code'] as num?)?.toInt() ?? 0,
        detail: (j['detail'] as String?) ?? '',
      );

  final String name;

  /// The pin or bus, e.g. "GPIO 6" or "I2C 0x76". Meaningless to a caregiver
  /// and invaluable to whoever is holding the board.
  final String where;

  /// The panel's word: OK, quiet, FAULT, not fitted.
  final String state;

  /// StState: 0 unknown, 1 OK, 2 quiet, 3 FAULT, 4 not fitted.
  final int code;

  /// A live value the component last reported, e.g. "28.4 C".
  final String detail;

  bool get healthy => code == 1;
  bool get faulty => code == 3;
  bool get absent => code == 4;

  /// Quiet is the interesting one: it worked before and has not been heard from
  /// since. Not a fault, not health - a question.
  bool get quiet => code == 2;
}

/// A fixed [PanelState] for the widget tests and for working on the interface
/// with no panel to hand.
///
/// The values are the ones the real panel reported on 21 September 2026: a room
/// at 31.0 C and 74 % humidity, which gives a heat index of 38.9 C and a
/// genuine level-2 warning; mains present; the appliance circuit idle; 18 of 19
/// fitted components healthy with the anomaly model honestly declared absent.
///
/// This is no longer where the app gets its data. That is [PanelState.fromJson]
/// by way of [PanelApi], and the screens cannot tell the difference - which is
/// the point of both of them producing the same type.
class PanelSource {
  static PanelState mock({bool alarm = false, int alarmId = 1}) => PanelState(
        siteName: 'Nanay/Tatay',
        personName: 'Bahay',
        link: Link.local,
        alarmActive: alarm,
        alarmId: alarmId,
        alarmTitle: 'Bahay may have fallen',
        alarmDetail:
            'Detected by the ceiling sensor, with no movement since. '
            'Raised 09:38 AM, 21 Sep.',
        present: true,
        moving: true,
        lastMovement: '12 seconds ago',
        stillMinutes: 0,
        checkInMinutes: 120,
        panelOnline: true,
        temperatureC: 31.0,
        humidity: 74,
        heatIndexC: 38.9,
        mainsPresent: true,
        applianceAmps: 0.03,
        doorOpen: false,
        healthyCount: 18,
        fittedCount: 19,
        modelFitted: false,
        modules: const [
          ModuleInfo(
            name: 'Ceiling module',
            role: '60 GHz radar · fall and presence',
            online: true,
            lastHeard: '4 s ago',
            detail: 'Radar healthy · 0 packets lost',
          ),
          ModuleInfo(
            name: 'Portable help button',
            role: 'Planned — carried, not fixed to a wall',
            online: false,
            lastHeard: '—',
            detail: 'Not paired yet',
            paired: false,
          ),
        ],
      );
}
