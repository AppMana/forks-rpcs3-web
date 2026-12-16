import assert from 'node:assert/strict';
import {it as test} from 'vitest';
import {framePhaseWindow} from '../scripts/frame-phase-metrics.mjs';
const sample=(emuFlipId,submit)=>({emuFlipId,hostTimeMs:emuFlipId*10,phasesUs:{submit,present:2000,semaphoreWait:1000,limiter:0}});
test('phase accounting excludes work before the opening flip',()=>{
 const result=framePhaseWindow({flipTimings:[sample(10,9000),sample(11,1000),sample(12,3000)]},10,12);
 assert.equal(result.phases.submit.meanMs,2);
 assert.equal(result.phases.submit.fractionOfWall,0.2);
 assert.equal(result.phases.present.fractionOfWall,0.2);
 assert.equal(result.phases.semaphoreWait.meanMs,1);
});
test('encoder finish and queue submission are reported separately', () => {
 const opening = sample(10, 0);
 const flip = sample(11, 0);
 Object.assign(flip.phasesUs, {submitCommands: 4300, submitFinish: 200, submitQueue: 4000});
 const {phases} = framePhaseWindow({flipTimings: [opening, flip]}, 10, 11);
 assert.equal(phases.submitCommands.meanMs, 4.3);
 assert.equal(phases.submitFinish.meanMs, 0.2);
 assert.equal(phases.submitQueue.meanMs, 4);
});
test('FIFO idle causes are reported alongside total idle time', () => {
 const opening = sample(10, 0);
 const flip = sample(11, 0);
 Object.assign(flip.phasesUs, {fifoIdle: 7000, fifoEmpty: 4000, fifoSpin: 2000, fifoNop: 1000,
  fifoPutWait: 2600, fifoCommandWait: 1100, fifoNotifiedWait: 600, fifoReadyAfterTimeout: 400,
  flipSemaphoreWait: 500, semaphoreNotifiedWait: 600, semaphoreTimeoutWait: 300});
 const {phases} = framePhaseWindow({flipTimings: [opening, flip]}, 10, 11);
 assert.equal(phases.fifoIdle.meanMs, 7);
 assert.equal(phases.fifoEmpty.meanMs, 4);
 assert.equal(phases.fifoSpin.meanMs, 2);
 assert.equal(phases.fifoNop.meanMs, 1);
 assert.equal(phases.fifoPutWait.meanMs, 2.6);
 assert.equal(phases.fifoCommandWait.meanMs, 1.1);
 assert.equal(phases.fifoNotifiedWait.meanMs, 0.6);
 assert.equal(phases.fifoReadyAfterTimeout.meanMs, 0.4);
 assert.equal(phases.flipSemaphoreWait.meanMs, 0.5);
 assert.equal(phases.semaphoreNotifiedWait.meanMs, 0.6);
 assert.equal(phases.semaphoreTimeoutWait.meanMs, 0.3);
});
test('old reports remain unmeasured and incomplete timing windows are rejected',()=>{
 const samples=[sample(10,1),sample(11,1)];delete samples[1].phasesUs;
 const {phases} = framePhaseWindow({flipTimings:samples},10,11);
 assert.equal(phases.submit,null);
 assert.equal(phases.fifoPutWait,null);
 assert.throws(()=>framePhaseWindow({flipTimings:samples,timingDrops:1},10,11));
 assert.throws(()=>framePhaseWindow({flipTimings:samples},10,12));
 assert.throws(()=>framePhaseWindow({flipTimings:[samples[0],samples[0]]},10,11));
});
