export function parseDescriptorFingerprint(line) {
  const fingerprint = /\bfingerprint=([\da-f]{16})\b/i.exec(line)?.[1].toLowerCase();
  return fingerprint === "0000000000000000" ? undefined : fingerprint;
}

export function parseDescriptorSpan(line) {
  return /\bspan=([\da-f]{128})(?:\s|$)/i.exec(line)?.[1].toLowerCase();
}

function descriptorWordChanges(before, after) {
  if (!before || !after) return undefined;
  const changes = [];
  for (let offset = 0; offset < 64; offset += 4) {
    const previous = before.slice(offset * 2, offset * 2 + 8);
    const current = after.slice(offset * 2, offset * 2 + 8);
    if (previous !== current) changes.push({ offset, published: `0x${previous}`, read: `0x${current}` });
  }
  return changes;
}

export function pairDescriptorReads(events, opts, format, inWindow = () => true) {
  const filter = opts.search ? new RegExp(opts.search, "i") : null;
  const latest = new Map();
  const localStoreFields = new Map();
  const reads = [];
  const observations = { publishedWord: 0, overwrittenWord: 0, otherWord: 0, noPublication: 0 };
  const fingerprints = { matchingPublication: 0, differingPublication: 0, unavailable: 0 };
  let firstDivergence = null;
  let firstInterveningOverwrite = null;
  let firstPublicationSourceMismatch = null;
  for (const event of events) {
    const { ea, kind, pc } = event;
    let slot = latest.get(ea);
    if (!slot) {
      slot = { publications: 0 };
      latest.set(ea, slot);
    }
    if (kind === "publish") {
      slot.publication = event;
      slot.publications++;
      // The publication probe runs after the descriptor copy. An overlapping
      // PUT may already have changed the destination before it is sampled.
      if (event.sourceEa && event.sourceWord !== undefined && event.word !== event.sourceWord && inWindow(event)) {
        firstPublicationSourceMismatch ??= { ...format(event), priorPut: slot.put ? format(slot.put) : null };
      }
    }
    if (kind === "put") slot.put = event;
    if (kind === "publish" || kind === "put") slot.write = event;
    if (kind !== "get" || pc !== opts.descriptorGetPc || !inWindow(event)) continue;
    const observed = format(event);
    if (filter && !filter.test(JSON.stringify(observed))) continue;
    const { publication, put, write, publications } = slot;
    const hasSource = publication?.sourceEa && publication.sourceWord !== undefined;
    const expectedWord = hasSource ? publication.sourceWord : publication?.word;
    const matchesFingerprint = write => event.fingerprint && write?.fingerprint ? event.fingerprint === write.fingerprint : null;
    const fingerprintMatchesPublication = matchesFingerprint(publication);
    const fingerprintMatchesPut = matchesFingerprint(put);
    const observation = !publication ? "noPublication" : event.word === expectedWord ? "publishedWord" :
      write?.kind === "put" && event.word === write.word ? "overwrittenWord" : "otherWord";
    observations[observation]++;
    let localStoreAddress;
    const offset = event.offset ?? (Number.isInteger(event.transferEa) ? event.ea - event.transferEa : undefined);
    if (Number.isInteger(event.lsa) && Number.isInteger(offset) && offset >= 0) {
      localStoreAddress = `0x${((event.lsa + offset) & 0x3ffff).toString(16)}`;
      const field = localStoreFields.get(localStoreAddress) ?? { publishedWord: 0, overwrittenWord: 0, otherWord: 0, noPublication: 0 };
      field[observation]++;
      localStoreFields.set(localStoreAddress, field);
    }
    if (fingerprintMatchesPublication === null) fingerprints.unavailable++;
    else if (fingerprintMatchesPublication) fingerprints.matchingPublication++;
    else fingerprints.differingPublication++;

    const read = { ...observed, publicationsObserved: publications, priorWrite: write ? format(write) : null,
      priorPublication: publication ? format(publication) : null, priorPut: put ? format(put) : null,
      fingerprintMatchesPublication, fingerprintMatchesPut,
      ...(localStoreAddress ? { localStoreAddress } : {}),
      ...(hasSource ? { matchesPublicationSource: event.word === expectedWord } : {}),
      putRelativeToPublication: put && publication ? (put === write ? "after" : "before") : null };
    reads.push(read);
    if (!publication || (event.word === expectedWord && fingerprintMatchesPublication !== false)) continue;
    const describeDivergence = () => ({ ...read, changedWords: descriptorWordChanges(publication.span, event.span) });
    firstDivergence ??= describeDivergence();
    if (write?.kind === "put" && (fingerprintMatchesPut ?? (event.word === put.word))) {
      firstInterveningOverwrite ??= describeDivergence();
    }
  }
  return { records: events.length, matches: reads.length, observations, fingerprints,
    localStoreFields: Object.fromEntries(localStoreFields), firstPublicationSourceMismatch, firstDivergence,
    firstInterveningOverwrite, reads: reads.slice(-Math.max(1, opts.top)) };
}

export function descriptorTimeline(report, result = report.result ?? report) {
  const structured = [
    result.shutdown?.descriptorTimeline, result.spuDispatchProfile?.descriptorTimeline, result.descriptorTimeline,
  ].find(events => events?.length);
  if (structured && !result.descriptorLogs?.length) return structured;

  const events = new Map(structured?.map(event => [event.seq, event]));
  for (const line of result.descriptorLogs ?? report.browserConsole ?? []) {
    const fingerprint = parseDescriptorFingerprint(line);
    const span = parseDescriptorSpan(line);
    const completedFlip = Number(/\bcompleted_flip=(\d+)\b/.exec(line)?.[1]);
    const sample = {
      ...(fingerprint ? { fingerprint } : {}),
      ...(span ? { span } : {}),
      ...(Number.isSafeInteger(completedFlip) ? { completedFlip } : {}),
    };
    const dma = /SPU watched EA history: seq=(\d+) direction=(GET|PUT) thread=(0x[\da-f]+) pc=(0x[\da-f]+) ea=(0x[\da-f]+) word=(0x[\da-f]+)(?: code=([\da-f]{24}))?(?: transfer_ea=(0x[\da-f]+) lsa=(0x[\da-f]+) size=(0x[\da-f]+))?/i.exec(line);
    if (dma) {
      const [, seq, direction, thread, pc, ea, word, code, transferEa, lsa, size] = dma;
      if (events.has(Number(seq))) continue;
      events.set(Number(seq), { seq: Number(seq), kind: direction.toLowerCase(),
        thread: Number(thread), pc: Number(pc), ea: Number(ea), word: Number(word), code,
        ...sample,
        ...(transferEa ? { transferEa: Number(transferEa), lsa: Number(lsa), size: Number(size), offset: Number(ea) - Number(transferEa) } : {}) });
      continue;
    }
    const publish = /PPU descriptor publish history: seq=(\d+) thread=(0x[\da-f]+) pc=(0x[\da-f]+) ea=(0x[\da-f]+) word=(0x[\da-f]+)(?: source_ea=(0x[\da-f]+) source_word=(0x[\da-f]+))?/i.exec(line);
    if (publish) {
      const [, seq, thread, pc, ea, word, sourceEa, sourceWord] = publish;
      if (events.has(Number(seq))) continue;
      events.set(Number(seq), { seq: Number(seq), kind: "publish",
        thread: Number(thread), pc: Number(pc), ea: Number(ea), word: Number(word),
        ...sample,
        ...(Number(sourceEa) ? { sourceEa: Number(sourceEa), sourceWord: Number(sourceWord) } : {}) });
    }
  }
  return [...events.values()].sort((a, b) => a.seq - b.seq);
}
