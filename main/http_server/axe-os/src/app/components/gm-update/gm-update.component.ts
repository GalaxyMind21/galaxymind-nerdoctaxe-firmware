import { Component, Input, OnDestroy, OnInit } from '@angular/core';
import { HttpClient, HttpHeaders } from '@angular/common/http';
import { switchMap } from 'rxjs/operators';
import { OtpAuthService, EnsureOtpResult } from '../../services/otp-auth.service';

export interface GmUpdateStatus {
  enabled: boolean;
  includePrereleases: boolean;
  autoInstall: boolean;
  current: string;
  state: 'idle' | 'checking' | 'up-to-date' | 'available' | 'error';
  error: string;
  lastCheckAgoSec: number;
  nextCheckInSec: number;
  repo: string;
  latest?: { tag: string; prerelease: boolean; published: string; url: string; notes: string; fwSize: number; wwwSize: number };
  install: { running: boolean; pending: boolean; step: string; progress: number; error: string };
}

// Galaxy Mind update channel UI. Talks only to this miner's /api/gm/update (the firmware checks
// Galaxy Mind's own GitHub releases; it never offers upstream or stock firmware).
@Component({
  selector: 'app-gm-update',
  templateUrl: './gm-update.component.html',
  styleUrls: ['./gm-update.component.scss'],
})
export class GmUpdateComponent implements OnInit, OnDestroy {
  @Input() mode: 'banner' | 'card' = 'banner';
  public st?: GmUpdateStatus;
  public showNotes = false;
  public busy = false;
  public msg = '';
  public installing = false;
  private timer?: any;
  private rebootTimer?: any;
  private destroyed = false;

  constructor(private http: HttpClient, private otpAuth: OtpAuthService) {}

  ngOnInit() { this.load(); }
  ngOnDestroy() { this.destroyed = true; clearTimeout(this.timer); clearInterval(this.rebootTimer); }

  private schedule(ms: number) {
    clearTimeout(this.timer);
    if (!this.destroyed) this.timer = setTimeout(() => this.load(), ms);
  }

  load() {
    this.http.get<GmUpdateStatus>('/api/gm/update').subscribe({
      next: (s) => {
        this.st = s;
        this.installing = !!(s.install?.running || s.install?.pending);
        if (s.install?.step === 'rebooting') this.waitForReboot();
        this.schedule(this.installing ? 2000 : s.state === 'checking' ? 2000 : 60000);
      },
      error: () => this.schedule(this.installing ? 2000 : 60000),
    });
  }

  private waitForReboot() {
    if (this.rebootTimer) return;
    setTimeout(() => {
      this.rebootTimer = setInterval(() => {
        this.http.get('/api/system/info').subscribe({
          next: () => { clearInterval(this.rebootTimer); setTimeout(() => window.location.reload(), 2000); },
          error: () => {},
        });
      }, 2000);
    }, 6000);
  }

  get available(): boolean { return this.st?.state === 'available' && !!this.st.latest; }
  get visible(): boolean { return this.mode === 'card' || this.available || this.installing; }

  short(tag?: string): string { return (tag || '').replace(/^GalaxyMind-/, ''); }

  ago(sec: number): string {
    if (sec < 0) return 'not yet';
    if (sec < 90) return 'just now';
    if (sec < 5400) return Math.round(sec / 60) + ' min ago';
    return Math.round(sec / 3600) + ' h ago';
  }

  stepLabel(): string {
    switch (this.st?.install?.step) {
      case 'verifying': return 'Verifying checksums';
      case 'downloading_firmware': return 'Downloading firmware';
      case 'downloading_webui': return 'Downloading web UI';
      case 'rebooting': return 'Done. Restarting the miner';
      case 'error': return 'Install failed';
      default: return 'Starting';
    }
  }

  checkNow() {
    this.busy = true;
    this.msg = '';
    this.http.post('/api/gm/update/check', {}).subscribe({
      next: () => { this.busy = false; this.schedule(1500); },
      error: () => { this.busy = false; this.msg = 'A check is already running.'; },
    });
  }

  install() {
    if (!this.available) return;
    this.otpAuth.ensureOtp$('', 'Install update', 'Enter your authenticator code to install this update.')
      .pipe(switchMap(({ totp }: EnsureOtpResult) => {
        let headers = new HttpHeaders();
        if (totp) headers = headers.set('X-TOTP', totp);
        this.installing = true;
        this.msg = '';
        return this.http.post('/api/gm/update/install', {}, { headers });
      }))
      .subscribe({
        next: () => this.schedule(1500),
        error: () => { this.installing = false; this.msg = 'Could not start the update.'; },
      });
  }

  setOpt(key: 'enabled' | 'includePrereleases' | 'autoInstall', value: boolean) {
    if (!this.st) return;
    this.otpAuth.ensureOtp$('', 'Update settings', 'Enter your authenticator code to change update settings.')
      .pipe(switchMap(({ totp }: EnsureOtpResult) => {
        let headers = new HttpHeaders();
        if (totp) headers = headers.set('X-TOTP', totp);
        return this.http.patch('/api/gm/update', { [key]: value }, { headers });
      }))
      .subscribe({
        next: () => { this.msg = 'Saved.'; this.load(); },
        error: () => { this.msg = 'Could not save.'; this.load(); },
      });
  }
}
