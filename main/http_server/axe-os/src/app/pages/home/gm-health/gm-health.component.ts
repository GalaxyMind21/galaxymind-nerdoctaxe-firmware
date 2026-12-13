import { Component, Input } from '@angular/core';
import { SystemService } from '../../../services/system.service';

// Galaxy Mind health panel: VRM phases, thermal governor, limits and recovery history.
@Component({
  selector: 'app-gm-health',
  templateUrl: './gm-health.component.html',
  styleUrls: ['./gm-health.component.scss'],
})
export class GmHealthComponent {
  @Input() info: any;
  public busy = false;
  public msg = '';

  constructor(private systemService: SystemService) {}

  get gm(): any { return this.info?.galaxymind; }

  pct(v: number, lim: number): number {
    if (!lim) return 0;
    return Math.max(0, Math.min(100, (v / lim) * 100));
  }
  level(v: number, lim: number, margin: number): string {
    if (!lim) return 'ok';
    if (v >= lim - 2) return 'crit';
    if (v >= lim - (margin || 5)) return 'warn';
    return 'ok';
  }
  phases(): { n: number; off: boolean }[] {
    const count = this.gm?.phases?.count || 0;
    const mask = this.gm?.phases?.disabledMask || 0;
    return Array.from({ length: count }, (_, i) => ({ n: i + 1, off: (mask & (1 << i)) !== 0 }));
  }
  fmtUptime(s: number): string {
    if (s < 60) return s + 's';
    if (s < 3600) return Math.floor(s / 60) + 'm';
    return Math.floor(s / 3600) + 'h' + Math.floor((s % 3600) / 60) + 'm';
  }
  hex(c: number): string { return '0x' + (c >>> 0).toString(16).padStart(8, '0'); }

  private patch(body: any, ok: string) {
    this.busy = true;
    this.msg = '';
    this.systemService.updateSystem(undefined, body).subscribe({
      next: () => { this.busy = false; this.msg = ok; },
      error: () => { this.busy = false; this.msg = 'Update failed (OTP enabled? use Settings).'; },
    });
  }
  // Galaxy Mind factory default: Operation Bitcoin veterans pool (all rewards go to Operation Bitcoin)
  donatingToDefault(info: any): boolean {
    const url = String(info?.stratumURL || '').toLowerCase();
    return url.includes('hydrapool.operationbitcoin.io') && String(info?.stratumUser || '') === 'galaxymind.nerdoctaxe';
  }
  toggleGovernor() {
    this.patch({ gmGovEnabled: !this.gm?.governor?.enabled }, 'Governor setting saved.');
  }
  redetect() {
    if (!confirm('Re-test all VRM phases on the next restart? Use this only after a hardware repair.')) return;
    this.patch({ gmPhaseRedetect: true }, 'Phase re-detect armed. Restart the miner to run it.');
  }
}
