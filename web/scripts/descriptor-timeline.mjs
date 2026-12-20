export function parseDescriptorFingerprint(line) {
  const fingerprint = /\bfingerprint=([\da-f]{16})\b/i.exec(line)?.[1].toLowerCase();
  return fingerprint === "0000000000000000" ? undefined : fingerprint;
}

export function descriptorTimeline(report, result = report.result ?? report) {
  const structured = [
    result.shutdown?.descriptorTimeline, result.spuDispatchProfile?.descriptorTimeline, result.descriptorTimeline,
  ].find(events => events?.length);
  if (structured) return structured;

  const events = new Map();
  for (const line of report.browserConsole ?? []) {
    const fingerprint = parseDescriptorFingerprint(line);
    const completedFlip = Number(/\bcompleted_flip=(\d+)\b/.exec(line)?.[1]);
    const sample = {
      ...(fingerprint ? { fingerprint } : {}),
      ...(Number.isSafeInteger(completedFlip) ? { completedFlip } : {}),
    };
    const dma = /SPU watched EA history: seq=(\d+) direction=(GET|PUT) thread=(0x[\da-f]+) pc=(0x[\da-f]+) ea=(0x[\da-f]+) word=(0x[\da-f]+)(?: code=([\da-f]{24}))?(?: transfer_ea=(0x[\da-f]+) lsa=(0x[\da-f]+) size=(0x[\da-f]+))?/i.exec(line);
    if (dma) {
      const [, seq, direction, thread, pc, ea, word, code, transferEa, lsa, size] = dma;
      events.set(Number(seq), { seq: Number(seq), kind: direction.toLowerCase(),
        thread: Number(thread), pc: Number(pc), ea: Number(ea), word: Number(word), code,
        ...sample,
        ...(transferEa ? { transferEa: Number(transferEa), lsa: Number(lsa), size: Number(size) } : {}) });
      continue;
    }
    const publish = /PPU descriptor publish history: seq=(\d+) thread=(0x[\da-f]+) pc=(0x[\da-f]+) ea=(0x[\da-f]+) word=(0x[\da-f]+)(?: source_ea=(0x[\da-f]+) source_word=(0x[\da-f]+))?/i.exec(line);
    if (publish) {
      const [, seq, thread, pc, ea, word, sourceEa, sourceWord] = publish;
      events.set(Number(seq), { seq: Number(seq), kind: "publish",
        thread: Number(thread), pc: Number(pc), ea: Number(ea), word: Number(word),
        ...sample,
        ...(Number(sourceEa) ? { sourceEa: Number(sourceEa), sourceWord: Number(sourceWord) } : {}) });
    }
  }
  return [...events.values()].sort((a, b) => a.seq - b.seq);
}
