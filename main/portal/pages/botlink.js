(function () {
  var currentUrl = '';

  function renderQr(container, text) {
    if (!container) return;
    container.textContent = '';
    if (typeof qrcode !== 'function') {
      container.textContent = '二维码库未加载';
      return;
    }
    try {
      var qr = qrcode(0, 'M');
      qr.addData(text);
      qr.make();
      var count = qr.getModuleCount();
      var scale = Math.max(3, Math.floor(200 / (count + 8)));
      var margin = 4;
      var size = (count + margin * 2) * scale;
      var canvas = document.createElement('canvas');
      canvas.width = size;
      canvas.height = size;
      canvas.setAttribute('role', 'img');
      canvas.setAttribute('aria-label', '飞书二维码');
      var context = canvas.getContext('2d');
      if (!context) {
        container.textContent = '二维码生成失败';
        return;
      }
      context.fillStyle = '#ffffff';
      context.fillRect(0, 0, size, size);
      context.fillStyle = '#000000';
      for (var row = 0; row < count; row++) {
        for (var col = 0; col < count; col++) {
          if (qr.isDark(row, col)) {
            context.fillRect((col + margin) * scale,
                             (row + margin) * scale, scale, scale);
          }
        }
      }
      container.appendChild(canvas);
    } catch (error) {
      container.textContent = '二维码生成失败';
    }
  }

  window.xcoreRenderQr = renderQr;

  window.xcoreUpdateBotEntry = function (feishu) {
    var card = document.getElementById('bot-card');
    var link = document.getElementById('bot-link');
    var qr = document.getElementById('bot-qr');
    if (!card || !link || !qr) return;

    var appId = feishu && feishu.app_id ? String(feishu.app_id).trim() : '';
    var show = appId !== '';
    card.hidden = !show;
    if (!show) {
      currentUrl = '';
      link.hidden = true;
      link.removeAttribute('href');
      qr.textContent = '';
      return;
    }

    link.hidden = false;
    var url = 'https://applink.feishu.cn/client/bot/open?appId=' +
      encodeURIComponent(appId);
    if (url === currentUrl) return;
    currentUrl = url;
    link.href = url;
    renderQr(qr, url);
  };
})();
