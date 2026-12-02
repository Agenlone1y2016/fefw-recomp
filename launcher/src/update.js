import { api, errText } from './util.js';

/** The launcher's update state, shared by the nav and the About page. */
export const upd = {
  check: null, // the last check_update answer
  checking: false,
  error: '',
  status: { state: 'idle' }, // update-status
  listeners: new Set(),
};

let checkSeq = 0;

export function notify() {
  upd.listeners.forEach((fn) => fn());
}

export async function checkNow({ clear = false } = {}) {
  const seq = ++checkSeq;
  if (clear) upd.check = null;
  upd.checking = true;
  upd.error = '';
  notify();
  try {
    const res = await api('check_update');
    if (seq !== checkSeq) return;
    upd.check = res;
  } catch (e) {
    if (seq !== checkSeq) return;
    upd.error = errText(e);
  }
  upd.checking = false;
  notify();
}

export const available = () => !!(upd.check && upd.check.package && upd.check.newer && upd.check.latest);
export const downgradeAvailable = () => !!(upd.check && upd.check.package && !upd.check.newer && upd.check.downgrade && upd.check.latest);
