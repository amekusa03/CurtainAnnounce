#include "http_server.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "spiffs_storage.h"
#include "app_config.h"
#include "wifi_manager.h"
#include "cast_client.h"
#include "announce_history.h"
#include "thermal_logic.h"

static const char *TAG = "HTTP_SERVER";
static httpd_handle_t s_server = NULL;

#define SCRATCH_BUFSIZE 1024

static bool s_cast_in_progress = false;

// Task to play test audio on Google Home without blocking HTTP server
static void test_cast_task(void *pvParameters)
{
    char media_url[256];
    snprintf(media_url, sizeof(media_url), "http://%s%s",
             wifi_manager_get_ip_str(), AUDIO_TEST_PATH);

    ESP_LOGI(TAG, "Triggering test cast to %s: %s", CONFIG_GOOGLE_HOME_IP, media_url);
    esp_err_t res = cast_client_play_url(CONFIG_GOOGLE_HOME_IP, CONFIG_GOOGLE_HOME_PORT, media_url);

    climate_sample_t latest;
    bool has_sample = thermal_logic_get_latest_sample(&latest);
    float out_t = has_sample ? latest.outdoor_temp : 0.0f;
    float in_t = has_sample ? latest.indoor_temp : 0.0f;
    float lx = has_sample ? latest.lux : 0.0f;

    announce_history_add("テスト再生",
                         res == ESP_OK ? "Web管理画面よりテスト実行 (再生成功)" : "Web管理画面よりテスト実行 (接続失敗)",
                         out_t, in_t, lx, res == ESP_OK);

    s_cast_in_progress = false;
    vTaskDelete(NULL);
}

// Handler to trigger Google Home Cast
static esp_err_t test_cast_handler(httpd_req_t *req)
{
    if (s_cast_in_progress) {
        const char *resp = "{\"status\":\"busy\",\"message\":\"Cast already in progress\"}";
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, resp, strlen(resp));
        return ESP_OK;
    }
    s_cast_in_progress = true;
    xTaskCreate(test_cast_task, "test_cast_task", 16384, NULL, 5, NULL);
    const char *resp = "{\"status\":\"ok\",\"message\":\"Test cast requested\"}";
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

// Handler for /api/status
static esp_err_t status_api_handler(httpd_req_t *req)
{
    climate_sample_t latest;
    bool has_sample = thermal_logic_get_latest_sample(&latest);
    curtain_state_t c_state = thermal_logic_get_curtain_state();
    window_state_t w_state = thermal_logic_get_window_state();

    const char *c_state_str = thermal_logic_curtain_state_to_str(c_state);
    const char *w_state_str = thermal_logic_window_state_to_str(w_state);

    char resp[450];
    snprintf(resp, sizeof(resp),
        "{\"curtain_state\":\"%s\",\"window_state\":\"%s\",\"outdoor_temp\":%.1f,\"indoor_temp\":%.1f,\"lux\":%.1f,\"has_sample\":%s}",
        c_state_str,
        w_state_str,
        has_sample ? latest.outdoor_temp : 0.0f,
        has_sample ? latest.indoor_temp : 0.0f,
        has_sample ? latest.lux : 0.0f,
        has_sample ? "true" : "false"
    );

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

// Handler for /api/history
static esp_err_t history_api_handler(httpd_req_t *req)
{
    announce_history_item_t *items = (announce_history_item_t *)malloc(sizeof(announce_history_item_t) * ANNOUNCE_HISTORY_MAX_ENTRIES);
    if (!items) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int count = announce_history_get_items(items, ANNOUNCE_HISTORY_MAX_ENTRIES);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send_chunk(req, "[", 1);

    char item_buf[512];
    for (int i = 0; i < count; i++) {
        int len = snprintf(item_buf, sizeof(item_buf),
            "%s{\"time\":\"%s\",\"action\":\"%s\",\"detail\":\"%s\",\"out_temp\":%.1f,\"in_temp\":%.1f,\"lux\":%.1f,\"success\":%s}",
            (i > 0) ? "," : "",
            items[i].time_str,
            items[i].action_name,
            items[i].detail,
            items[i].outdoor_temp,
            items[i].indoor_temp,
            items[i].lux,
            items[i].success ? "true" : "false"
        );
        httpd_resp_send_chunk(req, item_buf, len);
    }

    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);

    free(items);
    return ESP_OK;
}

// Handler for /api/graph (streaming 24h temperature and lux samples)
static esp_err_t graph_api_handler(httpd_req_t *req)
{
    int count = thermal_logic_get_graph_count();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_send_chunk(req, "[", 1);

    if (count > 0) {
        #define GRAPH_CHUNK_SAMPLES 16
        graph_sample_t chunk_buf[GRAPH_CHUNK_SAMPLES];
        char json_buf[1024];

        int sent = 0;
        while (sent < count) {
            int to_read = count - sent;
            if (to_read > GRAPH_CHUNK_SAMPLES) to_read = GRAPH_CHUNK_SAMPLES;
            int n = thermal_logic_get_graph_samples_range(chunk_buf, sent, to_read);
            if (n <= 0) break;

            int offset = 0;
            for (int i = 0; i < n; i++) {
                int len = snprintf(json_buf + offset, sizeof(json_buf) - offset,
                    "%s{\"t\":%lu,\"out\":%.1f,\"in\":%.1f,\"lx\":%.1f}",
                    (sent + i > 0) ? "," : "",
                    (unsigned long)chunk_buf[i].timestamp,
                    chunk_buf[i].outdoor_temp,
                    chunk_buf[i].indoor_temp,
                    chunk_buf[i].lux);
                if (len > 0) {
                    offset += len;
                }
                if (sizeof(json_buf) - offset < 80) {
                    httpd_resp_send_chunk(req, json_buf, offset);
                    offset = 0;
                }
            }
            if (offset > 0) {
                httpd_resp_send_chunk(req, json_buf, offset);
            }
            sent += n;
        }
    }

    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// Root Dashboard Handler
static esp_err_t root_get_handler(httpd_req_t *req)
{
    const char *html =
        "<!DOCTYPE html>"
        "<html lang=\"ja\"><head><meta charset=\"UTF-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">"
        "<title>窓とカーテン開閉予測システム</title>"
        "<style>"
        "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;margin:16px;background:#f0f2f5;color:#333;}"
        ".container{max-width:680px;margin:0 auto;}"
        ".card{background:#fff;border-radius:12px;padding:20px;margin-bottom:16px;box-shadow:0 2px 8px rgba(0,0,0,0.06);}"
        "h1{font-size:20px;margin:0 0 12px 0;color:#1a73e8;display:flex;align-items:center;gap:8px;}"
        "h2{font-size:15px;margin:0 0 12px 0;color:#555;border-bottom:1px solid #eee;padding-bottom:6px;}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(120px,1fr));gap:10px;margin-bottom:12px;}"
        ".stat-box{background:#f8f9fa;border-radius:8px;padding:12px;text-align:center;}"
        ".stat-label{font-size:12px;color:#777;margin-bottom:4px;}"
        ".stat-val{font-size:17px;font-weight:bold;color:#1a73e8;}"
        ".btn{background:#1a73e8;color:#fff;border:none;padding:12px 20px;border-radius:8px;font-size:15px;cursor:pointer;width:100%;font-weight:bold;transition:0.2s;}"
        ".btn:hover{background:#1557b0;}"
        "#cast-msg{margin-top:8px;font-size:13px;color:#28a745;display:none;text-align:center;}"
        "table{width:100%;border-collapse:collapse;font-size:13px;margin-top:8px;}"
        "th,td{padding:8px;text-align:left;border-bottom:1px solid #eee;}"
        "th{background:#f8f9fa;color:#666;font-weight:600;}"
        ".badge{display:inline-block;padding:2px 8px;border-radius:12px;font-size:11px;font-weight:bold;}"
        ".badge-ok{background:#e6f4ea;color:#137333;}"
        ".badge-err{background:#fce8e6;color:#c5221f;}"
        ".empty-row{text-align:center;color:#999;padding:16px;}"
        ".audio-item{margin:8px 0;padding:10px;background:#f8f9fa;border-radius:8px;}"
        ".audio-item label{font-weight:bold;display:block;margin-bottom:4px;font-size:13px;}"
        "audio{width:100%;height:32px;}"
        ".chart-header{display:flex;justify-content:space-between;align-items:center;margin-bottom:8px;}"
        ".chart-legend{display:flex;flex-wrap:wrap;justify-content:center;gap:12px;margin-bottom:10px;font-size:12px;color:#555;}"
        ".legend-item{display:flex;align-items:center;gap:5px;}"
        ".dot{width:9px;height:9px;border-radius:50%;display:inline-block;}"
        "#chart-wrap{position:relative;width:100%;min-height:180px;}"
        "#chart-svg{width:100%;height:auto;display:none;user-select:none;touch-action:none;}"
        "#chart-tooltip{position:absolute;display:none;background:rgba(20,25,35,0.92);color:#fff;padding:8px 12px;border-radius:8px;font-size:11px;line-height:1.5;pointer-events:none;z-index:20;box-shadow:0 4px 12px rgba(0,0,0,0.18);}"
        "</style></head><body>"
        "<div class=\"container\">"
        "<div class=\"card\">"
        "<h1>🏠 窓とカーテン開閉予測システム</h1>"
        "<p style=\"font-size:13px;color:#666;margin:0 0 16px 0;\">Google Home (192.168.11.7) 連携中</p>"
        "<h2>現在ステータス</h2>"
        "<div class=\"grid\">"
        "<div class=\"stat-box\"><div class=\"stat-label\">カーテン状態</div><div class=\"stat-val\" id=\"curtain-state\">--</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">窓 状態</div><div class=\"stat-val\" id=\"window-state\">--</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">外気照度</div><div class=\"stat-val\" id=\"lux-val\">-- lx</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">外気温</div><div class=\"stat-val\" id=\"out-temp-val\">-- ℃</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">室内温度</div><div class=\"stat-val\" id=\"in-temp-val\">-- ℃</div></div>"
        "</div>"
        "</div>"
        "<div class=\"card\">"
        "<div class=\"chart-header\">"
        "<h2 style=\"margin:0;border:none;padding:0;\">📈 直近24時間 環境グラフ</h2>"
        "<span id=\"chart-info\" style=\"font-size:12px;color:#777;\"></span>"
        "</div>"
        "<div class=\"chart-legend\">"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#ea4335;\"></span>室内温度 [℃]</span>"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#1a73e8;\"></span>外気温 [℃]</span>"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#f9ab00;\"></span>外気照度 [lx] (右軸)</span>"
        "</div>"
        "<div id=\"chart-wrap\">"
        "<div id=\"chart-msg\" style=\"text-align:center;color:#888;padding:40px 0;font-size:13px;\">グラフデータ取得中...</div>"
        "<svg id=\"chart-svg\" viewBox=\"0 0 600 240\"></svg>"
        "<div id=\"chart-tooltip\"></div>"
        "</div>"
        "</div>"
        "<div class=\"card\">"
        "<h2>Google Home 動作確認テスト</h2>"
        "<button class=\"btn\" onclick=\"testCast()\">Google Home でテスト音声を再生</button>"
        "<div id=\"cast-msg\">リクエスト送信済み（再生開始までお待ちください）</div>"
        "</div>"
        "<div class=\"card\">"
        "<h2>📢 アナウンス履歴（最新20件）</h2>"
        "<table><thead><tr><th>日時</th><th>内容</th><th>センサー状態</th><th>結果</th></tr></thead>"
        "<tbody id=\"history-body\"><tr><td colspan=\"4\" class=\"empty-row\">履歴を取得中...</td></tr></tbody>"
        "</table>"
        "</div>"
        "<div class=\"card\">"
        "<h2>内蔵音声ファイル一覧（ブラウザ試聴）</h2>"
        "<div class=\"audio-item\"><label>テスト音声 (test.mp3)</label><audio controls preload=\"none\" src=\"/test.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬・採光【カーテン開】(win_open.mp3)</label><audio controls preload=\"none\" src=\"/win_open.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬・断熱【カーテン閉】(win_close.mp3)</label><audio controls preload=\"none\" src=\"/win_close.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏・遮熱【カーテン閉】(sum_close.mp3)</label><audio controls preload=\"none\" src=\"/sum_close.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏・排熱【カーテン開】(sum_open.mp3)</label><audio controls preload=\"none\" src=\"/sum_open.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬春・日中換気【窓開け】(mid_vent.mp3)</label><audio controls preload=\"none\" src=\"/mid_vent.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬春・冷え込み【窓閉め】(win_vent_close.mp3)</label><audio controls preload=\"none\" src=\"/win_vent_close.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏秋・夕涼み【窓開け】(night_purge.mp3)</label><audio controls preload=\"none\" src=\"/night_purge.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏・朝の外気逆転【窓閉め】(morning_close.mp3)</label><audio controls preload=\"none\" src=\"/morning_close.mp3\"></audio></div>"
        "</div>"
        "</div>"
        "<script>"
        "let gGraphData=[];"
        "function updateStatus(){"
        "  fetch('/api/status').then(r=>r.json()).then(d=>{"
        "    document.getElementById('curtain-state').innerText = d.curtain_state || '--';"
        "    document.getElementById('window-state').innerText = d.window_state || '--';"
        "    document.getElementById('lux-val').innerText = d.has_sample ? d.lux.toFixed(1)+' lx' : '--';"
        "    document.getElementById('out-temp-val').innerText = d.has_sample ? d.outdoor_temp.toFixed(1)+' ℃' : '--';"
        "    document.getElementById('in-temp-val').innerText = d.has_sample ? d.indoor_temp.toFixed(1)+' ℃' : '--';"
        "  }).catch(e=>console.error(e));"
        "}"
        "function updateHistory(){"
        "  fetch('/api/history').then(r=>r.json()).then(data=>{"
        "    const tbody = document.getElementById('history-body');"
        "    if(!data || data.length===0){"
        "      tbody.innerHTML='<tr><td colspan=\"4\" class=\"empty-row\">まだアナウンス履歴はありません</td></tr>';"
        "      return;"
        "    }"
        "    let h='';"
        "    data.forEach(item=>{"
        "      const badge = item.success ? '<span class=\"badge badge-ok\">成功</span>' : '<span class=\"badge badge-err\">失敗</span>';"
        "      h+='<tr><td>'+item.time+'</td><td><b>'+item.action+'</b></td><td>'+item.detail+'</td><td>'+badge+'</td></tr>';"
        "    });"
        "    tbody.innerHTML=h;"
        "  }).catch(e=>console.error(e));"
        "}"
        "function updateGraph(){"
        "  fetch('/api/graph').then(r=>r.json()).then(data=>{"
        "    gGraphData=data;"
        "    renderGraph(data);"
        "  }).catch(e=>console.error(e));"
        "}"
        "function renderGraph(data){"
        "  const msg=document.getElementById('chart-msg');"
        "  const svg=document.getElementById('chart-svg');"
        "  const info=document.getElementById('chart-info');"
        "  if(!data||data.length===0){"
        "    msg.innerText='データ収集中（毎5分ごとに自動記録されます）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='';"
        "    return;"
        "  }"
        "  if(data.length===1){"
        "    msg.innerText='計測中（1件記録済: 次回計測でグラフ描画が始まります）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='1件記録済';"
        "    return;"
        "  }"
        "  msg.style.display='none';svg.style.display='block';"
        "  info.innerText=data.length+'件 ('+(data.length*5/60).toFixed(1)+'時間分)';"
        "  const W=600,H=240,pL=42,pR=45,pT=18,pB=26;"
        "  const pW=W-pL-pR,pH=H-pT-pB;"
        "  let minT=999,maxT=-999,maxL=300;"
        "  data.forEach(d=>{"
        "    if(d.in>-40){if(d.in<minT)minT=d.in;if(d.in>maxT)maxT=d.in;}"
        "    if(d.out>-40){if(d.out<minT)minT=d.out;if(d.out>maxT)maxT=d.out;}"
        "    if(d.lx>maxL)maxL=d.lx;"
        "  });"
        "  if(minT===999){minT=10;maxT=30;}"
        "  minT=Math.floor(minT-1);maxT=Math.ceil(maxT+1);"
        "  if(maxT-minT<4)maxT=minT+4;"
        "  maxL=Math.ceil(maxL/200)*200;"
        "  if(maxL<500)maxL=500;"
        "  const t0=data[0].t;"
        "  const t1=(data[data.length-1].t>t0)?data[data.length-1].t:t0+300;"
        "  const getX=t=>pL+((t-t0)/(t1-t0))*pW;"
        "  const getYT=v=>pT+pH-((v-minT)/(maxT-minT))*pH;"
        "  const getYL=l=>pT+pH-(Math.max(0,l)/maxL)*pH;"
        "  let s='';"
        "  const yTicks=4;"
        "  for(let i=0;i<=yTicks;i++){"
        "    const yVal=pT+(pH/yTicks)*i;"
        "    const tVal=maxT-((maxT-minT)/yTicks)*i;"
        "    const lVal=Math.round(maxL-(maxL/yTicks)*i);"
        "    s+='<line x1=\"'+pL+'\" y1=\"'+yVal+'\" x2=\"'+(pL+pW)+'\" y2=\"'+yVal+'\" stroke=\"#e5e7eb\" stroke-dasharray=\"3,3\"/>';"
        "    s+='<text x=\"'+(pL-6)+'\" y=\"'+(yVal+3)+'\" fill=\"#777\" font-size=\"10\" text-anchor=\"end\">'+tVal.toFixed(0)+'℃</text>';"
        "    s+='<text x=\"'+(pL+pW+6)+'\" y=\"'+(yVal+3)+'\" fill=\"#f9ab00\" font-size=\"10\" text-anchor=\"start\">'+lVal+'lx</text>';"
        "  }"
        "  const xTicks=Math.min(5,data.length);"
        "  for(let i=0;i<xTicks;i++){"
        "    const frac=i/(xTicks-1);"
        "    const xVal=pL+frac*pW;"
        "    const tVal=t0+frac*(t1-t0);"
        "    const dt=new Date(tVal*1000);"
        "    const timeStr=String(dt.getHours()).padStart(2,'0')+':'+String(dt.getMinutes()).padStart(2,'0');"
        "    s+='<text x=\"'+xVal+'\" y=\"'+(pT+pH+18)+'\" fill=\"#888\" font-size=\"10\" text-anchor=\"middle\">'+timeStr+'</text>';"
        "  }"
        "  let luxPts='';"
        "  data.forEach((d,i)=>{luxPts+=(i===0?'M ':' L ')+getX(d.t).toFixed(1)+' '+getYL(d.lx).toFixed(1);});"
        "  if(data.length>0){"
        "    s+='<path d=\"'+luxPts+' L '+getX(data[data.length-1].t).toFixed(1)+' '+(pT+pH)+' L '+getX(data[0].t).toFixed(1)+' '+(pT+pH)+' Z\" fill=\"rgba(249,171,0,0.12)\" stroke=\"#f9ab00\" stroke-width=\"1.2\"/>';"
        "  }"
        "  let outPts='';"
        "  data.forEach(d=>{if(d.out>-40)outPts+=getX(d.t).toFixed(1)+','+getYT(d.out).toFixed(1)+' ';});"
        "  s+='<polyline points=\"'+outPts+'\" fill=\"none\" stroke=\"#1a73e8\" stroke-width=\"2.5\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  let inPts='';"
        "  data.forEach(d=>{if(d.in>-40)inPts+=getX(d.t).toFixed(1)+','+getYT(d.in).toFixed(1)+' ';});"
        "  s+='<polyline points=\"'+inPts+'\" fill=\"none\" stroke=\"#ea4335\" stroke-width=\"2.5\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  s+='<g id=\"cursor-grp\" style=\"display:none;\">';"
        "  s+='<line id=\"cur-line\" x1=\"0\" y1=\"'+pT+'\" x2=\"0\" y2=\"'+(pT+pH)+'\" stroke=\"#666\" stroke-dasharray=\"3,3\"/>';"
        "  s+='<circle id=\"dot-in\" r=\"4\" fill=\"#ea4335\" stroke=\"#fff\" stroke-width=\"1.5\"/>';"
        "  s+='<circle id=\"dot-out\" r=\"4\" fill=\"#1a73e8\" stroke=\"#fff\" stroke-width=\"1.5\"/>';"
        "  s+='<circle id=\"dot-lux\" r=\"4\" fill=\"#f9ab00\" stroke=\"#fff\" stroke-width=\"1.5\"/>';"
        "  s+='</g>';"
        "  s+='<rect id=\"chart-overlay\" x=\"'+pL+'\" y=\"'+pT+'\" width=\"'+pW+'\" height=\"'+pH+'\" fill=\"transparent\" style=\"cursor:crosshair;\"/>';"
        "  svg.innerHTML=s;"
        "  attachChartEvents(pL,pW,pT,pH,minT,maxT,maxL,t0,t1);"
        "}"
        "function attachChartEvents(pL,pW,pT,pH,minT,maxT,maxL,t0,t1){"
        "  const overlay=document.getElementById('chart-overlay');"
        "  const svg=document.getElementById('chart-svg');"
        "  const grp=document.getElementById('cursor-grp');"
        "  const line=document.getElementById('cur-line');"
        "  const dotIn=document.getElementById('dot-in');"
        "  const dotOut=document.getElementById('dot-out');"
        "  const dotLux=document.getElementById('dot-lux');"
        "  const tt=document.getElementById('chart-tooltip');"
        "  const wrap=document.getElementById('chart-wrap');"
        "  if(!overlay||!gGraphData||gGraphData.length===0)return;"
        "  function onMove(e){"
        "    const rect=svg.getBoundingClientRect();"
        "    const cx=e.touches?e.touches[0].clientX:e.clientX;"
        "    const cy=e.touches?e.touches[0].clientY:e.clientY;"
        "    const svgX=((cx-rect.left)/rect.width)*600;"
        "    if(svgX<pL||svgX>pL+pW){onLeave();return;}"
        "    const tTarget=t0+((svgX-pL)/pW)*(t1-t0);"
        "    let best=gGraphData[0],bestDiff=Math.abs(best.t-tTarget);"
        "    for(let i=1;i<gGraphData.length;i++){"
        "      const diff=Math.abs(gGraphData[i].t-tTarget);"
        "      if(diff<bestDiff){bestDiff=diff;best=gGraphData[i];}"
        "    }"
        "    const ptX=pL+((best.t-t0)/(t1-t0))*pW;"
        "    const getYT=v=>pT+pH-((v-minT)/(maxT-minT))*pH;"
        "    const getYL=l=>pT+pH-(Math.max(0,l)/maxL)*pH;"
        "    grp.style.display='block';"
        "    line.setAttribute('x1',ptX);line.setAttribute('x2',ptX);"
        "    dotIn.setAttribute('cx',ptX);dotIn.setAttribute('cy',getYT(best.in));"
        "    dotOut.setAttribute('cx',ptX);dotOut.setAttribute('cy',getYT(best.out));"
        "    dotLux.setAttribute('cx',ptX);dotLux.setAttribute('cy',getYL(best.lx));"
        "    const dt=new Date(best.t*1000);"
        "    const mo=dt.getMonth()+1,da=dt.getDate();"
        "    const ho=String(dt.getHours()).padStart(2,'0'),mi=String(dt.getMinutes()).padStart(2,'0');"
        "    tt.innerHTML='<div style=\"font-weight:bold;margin-bottom:2px;\">'+mo+'/'+da+' '+ho+':'+mi+'</div>'"
        "      +'<div style=\"color:#ff8a80;\">● 室内: <b>'+(best.in>-40?best.in.toFixed(1)+' ℃':'--')+'</b></div>'"
        "      +'<div style=\"color:#82b1ff;\">● 外気: <b>'+(best.out>-40?best.out.toFixed(1)+' ℃':'--')+'</b></div>'"
        "      +'<div style=\"color:#ffe57f;\">● 照度: <b>'+best.lx.toFixed(1)+' lx</b></div>';"
        "    tt.style.display='block';"
        "    const wrapRect=wrap.getBoundingClientRect();"
        "    let left=cx-wrapRect.left+12;"
        "    if(left+130>wrapRect.width)left=cx-wrapRect.left-140;"
        "    let top=cy-wrapRect.top-55;"
        "    if(top<0)top=10;"
        "    tt.style.left=left+'px';"
        "    tt.style.top=top+'px';"
        "  }"
        "  function onLeave(){grp.style.display='none';tt.style.display='none';}"
        "  overlay.addEventListener('mousemove',onMove);"
        "  overlay.addEventListener('mouseleave',onLeave);"
        "  overlay.addEventListener('touchmove',onMove,{passive:true});"
        "  overlay.addEventListener('touchend',onLeave);"
        "}"
        "function testCast(){"
        "  const msg = document.getElementById('cast-msg');"
        "  msg.style.display = 'block';"
        "  fetch('/api/test_cast').then(r=>r.json()).then(()=>{"
        "    setTimeout(()=>{ msg.style.display='none'; updateHistory(); }, 4000);"
        "  });"
        "}"
        "updateStatus();"
        "updateHistory();"
        "updateGraph();"
        "setInterval(()=>{ updateStatus(); updateHistory(); }, 10000);"
        "setInterval(()=>{ updateGraph(); }, 60000);"
        "</script></body></html>";

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Expires", "0");
    httpd_resp_send(req, html, strlen(html));
    return ESP_OK;
}

static esp_err_t audio_get_handler(httpd_req_t *req)
{
    const char *uri = req->uri;

    // Route /api/test_cast
    if (strcmp(uri, "/api/test_cast") == 0) {
        return test_cast_handler(req);
    }

    // Route /api/status
    if (strcmp(uri, "/api/status") == 0) {
        return status_api_handler(req);
    }

    // Route /api/history
    if (strcmp(uri, "/api/history") == 0) {
        return history_api_handler(req);
    }

    // Route /api/graph
    if (strcmp(uri, "/api/graph") == 0) {
        return graph_api_handler(req);
    }

    // Route / or /index.html
    if (strcmp(uri, "/") == 0 || strcmp(uri, "/index.html") == 0) {
        return root_get_handler(req);
    }

    // Ignore favicon requests
    if (strcmp(uri, "/favicon.ico") == 0) {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }

    char filepath[600];
    if (strncmp(uri, "/spiffs/", 8) == 0) {
        snprintf(filepath, sizeof(filepath), "%s/%s", SPIFFS_BASE_PATH, uri + 8);
    } else if (strncmp(uri, "/voice/", 7) == 0) {
        snprintf(filepath, sizeof(filepath), "%s/%s", SPIFFS_BASE_PATH, uri + 7);
    } else if (uri[0] == '/') {
        snprintf(filepath, sizeof(filepath), "%s%s", SPIFFS_BASE_PATH, uri);
    } else {
        snprintf(filepath, sizeof(filepath), "%s/%s", SPIFFS_BASE_PATH, uri);
    }

    ESP_LOGI(TAG, "Requesting audio file: %s (method=%d)", filepath, req->method);

    FILE *fd = fopen(filepath, "rb");
    if (!fd) {
        ESP_LOGE(TAG, "Failed to open file : %s", filepath);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File does not exist");
        return ESP_FAIL;
    }

    struct stat st;
    stat(filepath, &st);
    char len_str[32];
    snprintf(len_str, sizeof(len_str), "%ld", st.st_size);

    httpd_resp_set_type(req, "audio/mpeg");
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
    httpd_resp_set_hdr(req, "Content-Length", len_str);

    if (req->method == HTTP_HEAD) {
        fclose(fd);
        return httpd_resp_send(req, NULL, 0);
    }

    char chunk[SCRATCH_BUFSIZE];
    size_t chunksize;
    do {
        chunksize = fread(chunk, 1, SCRATCH_BUFSIZE, fd);
        if (chunksize > 0) {
            if (httpd_resp_send_chunk(req, chunk, chunksize) != ESP_OK) {
                fclose(fd);
                ESP_LOGE(TAG, "File sending failed!");
                httpd_resp_send_chunk(req, NULL, 0);
                return ESP_FAIL;
            }
        }
    } while (chunksize != 0);

    fclose(fd);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static const httpd_uri_t uri_get = {
    .uri       = "/*",
    .method    = HTTP_GET,
    .handler   = audio_get_handler,
    .user_ctx  = NULL
};

static const httpd_uri_t uri_head = {
    .uri       = "/*",
    .method    = HTTP_HEAD,
    .handler   = audio_get_handler,
    .user_ctx  = NULL
};

esp_err_t http_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.max_uri_handlers = 8;
    config.max_open_sockets = 7;
    config.lru_purge_enable = true;
    config.stack_size = 12288;

    ESP_LOGI(TAG, "Starting HTTP server on port: '%d'", config.server_port);
    if (httpd_start(&s_server, &config) == ESP_OK) {
        httpd_register_uri_handler(s_server, &uri_get);
        httpd_register_uri_handler(s_server, &uri_head);
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Error starting server!");
    return ESP_FAIL;
}

void http_server_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}
