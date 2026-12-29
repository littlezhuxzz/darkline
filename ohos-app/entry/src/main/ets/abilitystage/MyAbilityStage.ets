import { AbilityStage, Want } from '@kit.AbilityKit';

let nextWinSeq: number = 1;

export default class MyAbilityStage extends AbilityStage {
  onNewProcessRequest(want: Want): string {
    const requested = want.parameters?.['windowInstanceKey'];
    if (typeof requested === 'string' && requested.length > 0) {
      return requested;
    }
    return `win_${Date.now()}_${nextWinSeq++}`;
  }
}
