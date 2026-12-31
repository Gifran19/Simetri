// File: lib/services/sensor_stream_service.dart

import 'dart:async';
import 'dart:math';

import 'package:firebase_core/firebase_core.dart';
import 'package:firebase_database/firebase_database.dart';
import 'package:flutter/foundation.dart';

import '../firebase_options.dart';
import '../models/scheduled_tariff.dart';
import '../models/sensor_reading.dart';
import 'auth_service.dart';
import 'device_service.dart';
import 'live_status.dart';

/// Service untuk streaming telemetri PZEM-004T dari ESP32 via Firebase RTDB
/// (`devices/{deviceId}/live`).
///
/// Prinsip:
/// 1. Mode pemantauan NYATA tidak pernah memakai simulator atau data dummy.
///    Jika tidak ada data, status = [LiveStatus.noData]; jika data lama,
///    [LiveStatus.offline]; jika PZEM gagal, [LiveStatus.sensorError], dst.
/// 2. Simulator hanya berjalan bila mode DEMO dipilih eksplisit saat build
///    (`--dart-define=SIMETRI_DEMO_MODE=true`) dan selalu berstatus
///    [LiveStatus.demo] (diberi label DEMO di UI).
/// 3. Perintah relay ditulis ke `devices/{deviceId}/control/power`. Keberhasilan
///    menulis TIDAK sama dengan relay berpindah; konfirmasi hanya dari telemetri
///    baru perangkat (lihat [evaluateRelayConfirmation]).
class SensorStreamService {
  static final SensorStreamService instance = SensorStreamService._internal();
  SensorStreamService._internal();

  String _activeDeviceId = 'SIMETRI_ESP32_001';
  String get activeDeviceId => _activeDeviceId;

  String get rtdbDevicePath => 'devices/$_activeDeviceId';
  String get rtdbLivePath => '$rtdbDevicePath/live';
  String get rtdbControlPath => '$rtdbDevicePath/control';

  /// Ganti target perangkat ESP32 secara dinamis
  void setActiveDeviceId(String deviceId) {
    final clean = deviceId.trim();
    if (clean.isNotEmpty && _activeDeviceId != clean) {
      _activeDeviceId = clean;
      _latest = null;
      streamError = null;
      _recompute();
      if (_isStreamingActive) {
        stopStreaming();
        startStreaming();
      }
    }
  }

  final StreamController<SensorReading> _controller = StreamController<SensorReading>.broadcast();

  /// Setiap telemetri (atau tick simulasi DEMO) yang diterima.
  Stream<SensorReading> get readingStream => _controller.stream;

  /// Status data saat ini. Dihitung ulang tiap 2 detik agar OFFLINE terdeteksi
  /// walaupun tidak ada event baru dari database.
  final ValueNotifier<LiveStatus> statusNotifier = ValueNotifier<LiveStatus>(LiveStatus.noData);
  LiveStatus get status => statusNotifier.value;

  SensorReading? _latest;

  /// Pembacaan terakhir yang diterima (null jika belum pernah ada).
  SensorReading? get latestReading => _latest;

  /// Pesan galat terakhir dari listener Firebase (mis. izin ditolak), atau null.
  String? streamError;

  StreamSubscription<DatabaseEvent>? _firebaseSub;
  StreamSubscription<DatabaseEvent>? _controlSub;
  Timer? _statusTimer;
  Timer? _simulationTimer;

  bool _isStreamingActive = false;

  /// Nilai tarif yang tersimpan di cloud (node control/tariff_per_kwh)
  double? _targetControlTariff;
  double? get targetControlTariff => _targetControlTariff;

  /// Notifier status sinkronisasi tarif antara Cloud dan ESP32
  final ValueNotifier<TariffSyncStatus> tariffSyncNotifier =
      ValueNotifier<TariffSyncStatus>(TariffSyncStatus.noData);
  TariffSyncStatus get tariffSyncStatus => tariffSyncNotifier.value;

  /// Notifier untuk tarif terjadwal yang akan aktif di masa mendatang
  final ValueNotifier<ScheduledTariff?> scheduledTariffNotifier =
      ValueNotifier<ScheduledTariff?>(null);
  ScheduledTariff? get scheduledTariff => scheduledTariffNotifier.value;

  // Akumulator energi simulasi DEMO (kWh) - hanya dipakai di mode DEMO
  double _simDailyEnergy = 0.0;
  double _simMonthlyEnergy = 0.0;
  final Random _random = Random();

  /// Label sumber data yang jujur untuk ditampilkan di UI.
  String get sourceLabel {
    switch (status) {
      case LiveStatus.demo:
        return 'DEMO - data simulasi (bukan perangkat nyata)';
      case LiveStatus.live:
      case LiveStatus.sensorStale:
      case LiveStatus.sensorError:
        return 'Firebase RTDB (perangkat: $_activeDeviceId)';
      case LiveStatus.offline:
        return 'Perangkat $_activeDeviceId offline';
      case LiveStatus.noData:
        if (!DefaultFirebaseOptions.isConfigured && !kDemoMode) {
          return 'Firebase belum dikonfigurasi';
        }
        return 'Menunggu data dari $_activeDeviceId';
    }
  }

  /// Cek apakah Firebase sudah siap digunakan
  bool get isFirebaseReady {
    try {
      return Firebase.apps.isNotEmpty;
    } catch (_) {
      return false;
    }
  }

  FirebaseDatabase? get _db {
    if (!isFirebaseReady) return null;
    try {
      return FirebaseDatabase.instance;
    } catch (_) {
      return null;
    }
  }

  void _recompute() {
    final next = evaluateLiveStatus(
      _latest,
      now: DateTime.now(),
      demo: kDemoMode && _simulationTimer != null,
    );
    if (statusNotifier.value != next) {
      statusNotifier.value = next;
    }
    _recomputeTariffSync();
  }

  void _recomputeTariffSync() {
    final next = evaluateTariffSync(
      controlTariff: _targetControlTariff,
      appliedTariff: _latest?.appliedTariffPerKwh,
      isDeviceReachable: status.deviceReachable,
    );
    if (tariffSyncNotifier.value != next) {
      tariffSyncNotifier.value = next;
    }
  }

  // -------------------------------------------------------------
  // START & STOP STREAM
  // -------------------------------------------------------------

  /// Mulai streaming. Mode nyata: dengarkan Firebase. Mode DEMO (eksplisit): simulasi.
  void startStreaming() {
    if (_isStreamingActive) return;
    _isStreamingActive = true;

    _statusTimer?.cancel();
    _statusTimer = Timer.periodic(const Duration(seconds: 2), (_) => _recompute());

    if (kDemoMode) {
      _startSimulation();
      return;
    }

    final db = _db;
    if (db != null) {
      _listenToFirebase(db);
    } else {
      streamError = 'Firebase belum dikonfigurasi atau belum diinisialisasi.';
      _recompute();
    }
  }

  /// Hentikan streaming data
  void stopStreaming() {
    _isStreamingActive = false;
    _firebaseSub?.cancel();
    _firebaseSub = null;
    _controlSub?.cancel();
    _controlSub = null;
    _simulationTimer?.cancel();
    _simulationTimer = null;
    _statusTimer?.cancel();
    _statusTimer = null;
  }

  // -------------------------------------------------------------
  // FIREBASE LISTENER (mode nyata; tanpa fallback simulator)
  // -------------------------------------------------------------

  Future<void> _listenToFirebase(FirebaseDatabase db) async {
    _firebaseSub?.cancel();
    _controlSub?.cancel();
    streamError = null;

    // Pastikan sesi autentikasi Firebase sudah terbit/aktif sebelum memulai listener RTDB
    try {
      await AuthService.instance.ensureAnonymousSession();
    } catch (_) {}

    if (!_isStreamingActive) return;

    try {
      final ref = db.ref(rtdbLivePath);
      _firebaseSub = ref.onValue.listen(
        (event) {
          if (!_isStreamingActive) return;
          streamError = null;

          final raw = event.snapshot.value;
          if (event.snapshot.exists && raw is Map) {
            try {
              final reading = SensorReading.fromMap(raw, isFromFirebase: true);
              _latest = reading;
              if (reading.appliedTariffPerKwh != null && reading.appliedTariffPerKwh! > 0) {
                DeviceService.setTariffFromCloud(reading.appliedTariffPerKwh!);
              }
              if (!_controller.isClosed) _controller.add(reading);
            } catch (e) {
              debugPrint('Error parsing Firebase sensor data: $e');
              _latest = null;
              streamError = 'Format data perangkat tidak dikenali.';
            }
          } else {
            // Node kosong: perangkat belum pernah mengirim data.
            _latest = null;
          }
          _recompute();
        },
        onError: (Object error) {
          debugPrint('Firebase stream error: $error');
          _latest = null;
          streamError = 'Gagal membaca data perangkat: $error';
          _recompute();

          // Jika terjadi permission-denied saat startup (misal token auth kadaluarsa),
          // paksa refresh token dan hubungkan ulang listener secara otomatis setelah 2 detik
          if (_isStreamingActive && error.toString().contains('permission-denied')) {
            Future.delayed(const Duration(seconds: 2), () async {
              if (_isStreamingActive && _latest == null) {
                try {
                  await AuthService.instance.ensureAnonymousSession(forceRefresh: true);
                } catch (_) {}
                final currentDb = _db;
                if (currentDb != null) {
                  _listenToFirebase(currentDb);
                }
              }
            });
          }
        },
      );

      // Listener node control untuk memantau perubahan tarif dan perintah cloud
      final controlRef = db.ref(rtdbControlPath);
      _controlSub = controlRef.onValue.listen(
        (event) {
          if (!_isStreamingActive) return;
          final raw = event.snapshot.value;
          if (event.snapshot.exists && raw is Map) {
            // Evaluasi tarif terjadwal (jika ada)
            final schedRaw = raw['scheduled_tariff'];
            if (schedRaw is Map) {
              final sched = ScheduledTariff.fromMap(schedRaw);
              if (sched.isDue) {
                // Tanggal jadwal sudah tiba -> promosikan ke tarif aktif secara otomatis!
                _promoteScheduledTariff(sched);
              } else {
                scheduledTariffNotifier.value = sched;
              }
            } else {
              scheduledTariffNotifier.value = null;
            }

            final t = raw['tariff_per_kwh'];
            if (t is num && t > 0) {
              final tariffVal = t.toDouble();
              _targetControlTariff = tariffVal;
              DeviceService.setTariffFromCloud(tariffVal);
              _recomputeTariffSync();
            }

            final b = raw['monthly_budget'];
            if (b is num && b > 0) {
              DeviceService.saveMonthlyBudget(b.toDouble());
            }

            final cut = raw['budget_auto_cutoff'];
            if (cut is bool) {
              DeviceService.saveBudgetAutoCutoff(cut);
            }
          }
        },
        onError: (Object error) {
          debugPrint('Firebase control stream error: $error');
        },
      );
    } catch (e) {
      debugPrint('Failed to attach Firebase stream: $e');
      streamError = 'Gagal menghubungkan listener: $e';
      _recompute();
    }
  }

  // -------------------------------------------------------------
  // SIMULATOR DEMO (hanya jika SIMETRI_DEMO_MODE=true)
  // -------------------------------------------------------------

  void _startSimulation() {
    if (!kDemoMode) return; // pengaman: tidak pernah aktif di mode nyata
    if (_simulationTimer != null && _simulationTimer!.isActive) return;

    _emitSimulatedTick();
    _simulationTimer = Timer.periodic(const Duration(seconds: 2), (timer) {
      if (!_isStreamingActive) {
        timer.cancel();
        return;
      }
      _emitSimulatedTick();
    });
    _recompute();
  }

  void _emitSimulatedTick() {
    final double voltage = 220.0 + (_random.nextDouble() * 5.0 - 2.5);
    final double current = 0.8 + (_random.nextDouble() * 1.7);
    final double pf = 0.94 + (_random.nextDouble() * 0.05);
    final double power = voltage * current * pf;
    final double frequency = 50.0 + (_random.nextDouble() * 0.16 - 0.08);

    final double addedKwh = (power * 2.0) / (3600.0 * 1000.0);
    _simDailyEnergy += addedKwh;
    _simMonthlyEnergy += addedKwh;

    final reading = SensorReading(
      voltage: double.parse(voltage.toStringAsFixed(1)),
      current: double.parse(current.toStringAsFixed(2)),
      power: double.parse(power.toStringAsFixed(1)),
      frequency: double.parse(frequency.toStringAsFixed(1)),
      powerFactor: double.parse(pf.toStringAsFixed(2)),
      energyKwh: double.parse(_simDailyEnergy.toStringAsFixed(3)),
      dailyEnergyKwh: double.parse(_simDailyEnergy.toStringAsFixed(3)),
      monthlyEnergyKwh: double.parse(_simMonthlyEnergy.toStringAsFixed(3)),
      relayState: false,
      timestamp: DateTime.now(),
      isFromFirebase: false,
    );

    _latest = reading;
    if (!_controller.isClosed) _controller.add(reading);
    _recompute();
  }

  // -------------------------------------------------------------
  // KONTROL RELAY
  // -------------------------------------------------------------

  /// Menulis perintah daya ke `devices/{id}/control/power`.
  ///
  /// Hasil `written` HANYA berarti server menerima penulisan. Itu bukan bukti
  /// perangkat menerimanya, apalagi bahwa relay/beban berubah. Tolak jika
  /// perangkat tidak terjangkau agar perintah tidak mengantre diam-diam.
  Future<RelayWriteResult> writeRelayCommand(bool powerOn) async {
    if (kDemoMode) return RelayWriteResult.demoNotSent;

    final db = _db;
    if (db == null) return RelayWriteResult.firebaseUnavailable;

    _recompute();
    if (!status.deviceReachable) return RelayWriteResult.deviceNotReachable;

    try {
      await db.ref(rtdbControlPath).update({
        'power': powerOn,
        'updated_at': ServerValue.timestamp,
      }).timeout(const Duration(seconds: 8));
      return RelayWriteResult.written;
    } on TimeoutException {
      return RelayWriteResult.timedOut;
    } on FirebaseException catch (e) {
      debugPrint('Relay command Firebase error: ${e.code}');
      if (e.code == 'permission-denied') return RelayWriteResult.permissionDenied;
      return RelayWriteResult.failed;
    } catch (e) {
      debugPrint('Relay command error: $e');
      return RelayWriteResult.failed;
    }
  }

  // -------------------------------------------------------------
  // PENGATURAN TARIF LISTRIK
  // -------------------------------------------------------------

  /// Menulis konfigurasi tarif listrik ke `devices/{id}/control/tariff_per_kwh`.
  ///
  /// Keberhasilan penulisan menandakan data tersimpan di Cloud.
  /// ESP32 akan membaca dan mengonfirmasikannya melalui `devices/{id}/live/tariff_per_kwh`.
  Future<TariffWriteResult> writeTariffCommand(double newTariff) async {
    if (newTariff <= 0.0 || newTariff > 100000.0) {
      return TariffWriteResult.invalidValue;
    }
    if (kDemoMode) return TariffWriteResult.demoNotSent;

    final db = _db;
    if (db == null) return TariffWriteResult.firebaseUnavailable;

    _targetControlTariff = newTariff;
    _recomputeTariffSync();

    try {
      await db.ref(rtdbControlPath).update({
        'tariff_per_kwh': newTariff,
        'updated_at': ServerValue.timestamp,
      }).timeout(const Duration(seconds: 8));

      return TariffWriteResult.written;
    } on TimeoutException {
      return TariffWriteResult.timedOut;
    } on FirebaseException catch (e) {
      debugPrint('Tariff command Firebase error: ${e.code}');
      if (e.code == 'permission-denied') return TariffWriteResult.permissionDenied;
      return TariffWriteResult.failed;
    } catch (e) {
      debugPrint('Tariff command error: $e');
      return TariffWriteResult.failed;
    }
  }

  /// Mempromosikan tarif terjadwal menjadi tarif aktif ketika waktu berlakunya telah tiba
  Future<void> _promoteScheduledTariff(ScheduledTariff sched) async {
    final db = _db;
    if (db == null) return;
    try {
      final controlRef = db.ref(rtdbControlPath);
      await controlRef.update({
        'tariff_per_kwh': sched.rate,
        'scheduled_tariff': null,
        'updated_at': ServerValue.timestamp,
      });
      scheduledTariffNotifier.value = null;
      DeviceService.updateTariff(sched.rate, sched.effectiveDateStr, sched.note);
      debugPrint('[TARIFF] Jadwal tarif Rp ${sched.rate}/kWh otomatis aktif!');
    } catch (e) {
      debugPrint('Error promoting scheduled tariff: $e');
    }
  }

  /// Menjadwalkan atau langsung menerapkan tarif baru.
  /// Jika [effectiveDate] adalah hari ini atau masa lalu -> langsung aktifkan sekarang.
  /// Jika [effectiveDate] adalah besok atau mendatang -> simpan di control/scheduled_tariff
  /// tanpa mengubah tarif aktif hari ini!
  Future<TariffWriteResult> scheduleOrApplyTariff({
    required double newTariff,
    required DateTime effectiveDate,
    required String dateLabel,
    String note = '',
  }) async {
    if (newTariff <= 0.0 || newTariff > 100000.0) {
      return TariffWriteResult.invalidValue;
    }
    if (kDemoMode) return TariffWriteResult.demoNotSent;

    final db = _db;
    if (db == null) return TariffWriteResult.firebaseUnavailable;

    final now = DateTime.now();
    final todayStart = DateTime(now.year, now.month, now.day);
    final effectiveStart = DateTime(effectiveDate.year, effectiveDate.month, effectiveDate.day);
    final isFuture = effectiveStart.isAfter(todayStart);

    final controlRef = db.ref(rtdbControlPath);

    try {
      if (isFuture) {
        // Terjadwal untuk masa depan: tarif hari ini TIDAK diubah!
        final sched = ScheduledTariff(
          rate: newTariff,
          effectiveTimestamp: effectiveStart.millisecondsSinceEpoch,
          effectiveDateStr: dateLabel,
          note: note,
        );
        await controlRef.update({
          'scheduled_tariff': sched.toMap(),
          'updated_at': ServerValue.timestamp,
        }).timeout(const Duration(seconds: 8));
        scheduledTariffNotifier.value = sched;
        return TariffWriteResult.written;
      } else {
        // Berlaku hari ini: langsung aktifkan
        _targetControlTariff = newTariff;
        _recomputeTariffSync();
        await controlRef.update({
          'tariff_per_kwh': newTariff,
          'scheduled_tariff': null,
          'updated_at': ServerValue.timestamp,
        }).timeout(const Duration(seconds: 8));
        scheduledTariffNotifier.value = null;
        DeviceService.updateTariff(newTariff, dateLabel, note);
        return TariffWriteResult.written;
      }
    } on TimeoutException {
      return TariffWriteResult.timedOut;
    } on FirebaseException catch (e) {
      debugPrint('Tariff command Firebase error: ${e.code}');
      if (e.code == 'permission-denied') return TariffWriteResult.permissionDenied;
      return TariffWriteResult.failed;
    } catch (e) {
      debugPrint('Tariff command error: $e');
      return TariffWriteResult.failed;
    }
  }

  /// Membatalkan jadwal perubahan tarif yang belum aktif
  Future<bool> cancelScheduledTariff() async {
    final db = _db;
    if (db == null) return false;
    try {
      final controlRef = db.ref(rtdbControlPath);
      await controlRef.child('scheduled_tariff').remove().timeout(const Duration(seconds: 8));
      scheduledTariffNotifier.value = null;
      return true;
    } catch (e) {
      debugPrint('Error canceling scheduled tariff: $e');
      return false;
    }
  }

  /// Memperbarui pengaturan target anggaran bulanan dan proteksi relay auto-cutoff ke Firebase RTDB
  Future<bool> updateMonthlyBudgetSettings({
    required double monthlyBudgetRp,
    required bool autoCutoffEnabled,
  }) async {
    await DeviceService.saveMonthlyBudget(monthlyBudgetRp);
    await DeviceService.saveBudgetAutoCutoff(autoCutoffEnabled);

    if (kDemoMode) return true;

    final db = _db;
    if (db == null) return true;

    try {
      await db.ref(rtdbControlPath).update({
        'monthly_budget': monthlyBudgetRp,
        'budget_auto_cutoff': autoCutoffEnabled,
        'updated_at': ServerValue.timestamp,
      }).timeout(const Duration(seconds: 8));
      return true;
    } catch (e) {
      debugPrint('Error updating monthly budget in RTDB: $e');
      return false;
    }
  }
}
