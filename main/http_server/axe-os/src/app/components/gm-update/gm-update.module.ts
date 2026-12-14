import { NgModule } from '@angular/core';
import { CommonModule } from '@angular/common';
import { NbButtonModule, NbCardModule, NbCheckboxModule } from '@nebular/theme';
import { GmUpdateComponent } from './gm-update.component';

@NgModule({
  declarations: [GmUpdateComponent],
  imports: [CommonModule, NbCardModule, NbButtonModule, NbCheckboxModule],
  exports: [GmUpdateComponent],
})
export class GmUpdateModule {}
