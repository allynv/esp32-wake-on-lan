(function () {
  function serverError(message) {
    var error = new Error(message);
    error.server = true;
    return error;
  }

  function request(url, options, timeout) {
    options = options || {};
    options.headers = options.headers || {};
    options.headers['X-XCore-Portal'] = '1';
    if (options.cache === undefined) options.cache = 'no-store';
    if (typeof AbortController === 'undefined') return fetch(url, options);
    var controller = new AbortController();
    var timer = setTimeout(function () { controller.abort(); }, timeout);
    options.signal = controller.signal;
    return fetch(url, options).finally(function () { clearTimeout(timer); });
  }

  function readResult(response) {
    return response.json().catch(function () {
      return {
        ok: false,
        error: response.status === 403
          ? '设置模式已结束，请重新长按 BOOT 进入设置模式'
          : '设备返回了无法识别的内容'
      };
    }).then(function (result) {
      if (!response.ok) {
        throw serverError((result && result.error) || ('HTTP ' + response.status));
      }
      if (!result || result.ok === false) {
        throw serverError((result && result.error) || '操作失败');
      }
      return result;
    });
  }

  function postJSON(url, payload, timeout) {
    var options = {method: 'POST', headers: {'Content-Type': 'application/json'}};
    if (payload !== undefined) {
      options.body = JSON.stringify(payload);
    }
    return request(url, options, timeout).then(readResult);
  }

  function fetchState() {
    return request('/api/state', {}, 8000).then(readResult);
  }

  function formatTime(value) {
    if (!value) return '—';
    var date = new Date(value * 1000);
    if (isNaN(date.getTime())) return '—';
    return date.toLocaleString();
  }

  function stateLabel(state) {
    var labels = {
      disabled: '未启用',
      incomplete: '配置不完整',
      waiting_wifi: '等待 WiFi',
      waiting_time: '等待对时',
      binding: '正在绑定',
      connecting: '长连接连接中',
      connected: '长连接已连接',
      idle: '已连接',
      error: '出错'
    };
    return labels[state] || state || '未知';
  }

  function feishuErrorInfo(feishu) {
    var error = (feishu && feishu.last_error) || '';
    if (!error) return {text: '', retry: false};
    var retry = feishu.state === 'connecting';
    var when = feishu.last_error_sec
      ? formatTime(feishu.last_error_sec) + '：' : '';
    return {
      text: (retry ? '上次尝试失败 ' : '') + when + error +
        (retry ? '（正在自动重试）' : ''),
      retry: retry
    };
  }

  function decodeHexSsid(hex) {
    if (!hex || hex.length % 2 !== 0) return '';
    if (typeof TextDecoder === 'undefined') return hex;
    try {
      var bytes = new Uint8Array(hex.length / 2);
      for (var i = 0; i < bytes.length; i++) {
        bytes[i] = parseInt(hex.substr(i * 2, 2), 16);
      }
      return new TextDecoder().decode(bytes);
    } catch (error) {
      return '';
    }
  }

  window.xcorePortal = {
    request: request,
    readResult: readResult,
    postJSON: postJSON,
    fetchState: fetchState,
    formatTime: formatTime,
    stateLabel: stateLabel,
    feishuErrorInfo: feishuErrorInfo,
    decodeHexSsid: decodeHexSsid
  };
})();
