Shader "Unlit/FishEyeSkybox"
{
    Properties
    {
        _FrontTex("Front FishEye Texture", 2D) = "white" {}
        _BackTex("Back FishEye Texture", 2D) = "white" {}
        _FrontUVTex("Front UV Texture (NV12)", 2D) = "gray" {}
        _BackUVTex("Back UV Texture (NV12)", 2D) = "gray" {}
        [Toggle(USE_NV12)] _UseNV12("Use NV12 Shader Conversion", Float) = 0
        _ColorSpace("Color Space (0=BT709, 1=BT601, 2=BT2020)", Float) = 0
        _FullRange("Full Color Range (0=Limited, 1=Full)", Float) = 0
        _FOV("FishEye FOV (Degrees)", Float) = 180.0
        _Scale("FishEye Scale", Float) = 1.0
        _Opacity("Opacity", Range(0,1)) = 1.0
        [Toggle]_Grayscale("Use Grayscale", Float) = 0

        [Toggle]_UseDistanceDesaturation("Use Distance Desaturation", Float) = 0
        // 👇 카메라 위치 및 기준점 위치를 외부에서 설정 가능하도록
        _CameraWorldPos("Camera World Position", Vector) = (0,0,0,0)
        _OriginWorldPos("Origin World Position", Vector) = (0,0,0,0)
    }

    SubShader
    {
        Tags { "Queue"="Transparent" "RenderType"="Transparent" }
        Cull Off ZWrite Off ZTest Always

        Pass
        {
            Blend SrcAlpha OneMinusSrcAlpha
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma multi_compile _ USE_NV12
            #include "UnityCG.cginc"

            sampler2D _FrontTex;
            sampler2D _BackTex;
            sampler2D _FrontUVTex, _BackUVTex;
            float _ColorSpace, _FullRange;
            float _FOV;
            float _Scale;
            float _Opacity;
            float _Grayscale;
            float _UseDistanceDesaturation;

            float4 _CameraWorldPos;
            float4 _OriginWorldPos;

            struct appdata
            {
                float4 vertex : POSITION;
            };

            struct v2f
            {
                float4 pos : SV_POSITION;
                float3 worldDir : TEXCOORD0;
            };

            v2f vert (appdata v)
            {
                v2f o;
                o.pos = UnityObjectToClipPos(v.vertex);
                o.worldDir = normalize(v.vertex.xyz);
                return o;
            }

            fixed4 SampleStreamColor(sampler2D yOrRgbaTex, sampler2D uvTex, float2 uv)
            {
                #ifdef USE_NV12
                float2 sampleUV = float2(uv.x, 1.0 - uv.y);
                float Y = tex2D(yOrRgbaTex, sampleUV).r;
                float2 UV = tex2D(uvTex, sampleUV).rg;
                float y = Y;
                float u = UV.x - 128.0 / 255.0;
                float v = UV.y - 128.0 / 255.0;
                if (_FullRange <= 0.5)
                {
                    y = (Y - 16.0 / 255.0) * (255.0 / 219.0);
                    u *= 255.0 / 224.0;
                    v *= 255.0 / 224.0;
                }
                float3 rgb;
                if (_ColorSpace > 1.5)
                    rgb = float3(y + 1.4746*v, y - 0.164553*u - 0.571353*v, y + 1.8814*u);
                else if (_ColorSpace > 0.5)
                    rgb = float3(y + 1.402*v, y - 0.344136*u - 0.714136*v, y + 1.772*u);
                else
                    rgb = float3(y + 1.5748*v, y - 0.187324*u - 0.468124*v, y + 1.8556*u);
                rgb = saturate(rgb);
                #ifndef UNITY_COLORSPACE_GAMMA
                rgb = GammaToLinearSpace(rgb);
                #endif
                return fixed4(rgb, 1.0);
                #else
                return tex2D(yOrRgbaTex, uv);
                #endif
            }

            fixed4 frag (v2f i) : SV_Target
            {
                float3 dir = normalize(i.worldDir);
                float halfFOV = radians(_FOV) * 0.5;

                float frontTheta = acos(clamp(dot(dir, float3(0, 0, 1)), -1.0, 1.0));
                float frontR = frontTheta / halfFOV;
                float frontPhi = atan2(dir.y, dir.x);
                float2 fishUV_front = float2(0.5, 0.5) + _Scale * float2(cos(frontPhi), sin(frontPhi)) * (frontR * 0.5);

                float backTheta = acos(clamp(dot(dir, float3(0, 0, -1)), -1.0, 1.0));
                float backR = backTheta / halfFOV;
                float backPhi = atan2(dir.y, dir.x) + 3.14159265;
                float2 fishUV_back = float2(0.5, 0.5) + _Scale * float2(cos(backPhi), sin(backPhi)) * (backR * 0.5);

                bool validFront = (frontR * _Scale <= 1.0);
                bool validBack = (backR * _Scale <= 1.0);

                fixed4 frontColor = SampleStreamColor(_FrontTex, _FrontUVTex, fishUV_front);
                fixed4 backColor = SampleStreamColor(_BackTex, _BackUVTex, float2(fishUV_back.x, 1.0 - fishUV_back.y));

                if (_Grayscale > 0.5)
                {
                    float fLum = dot(frontColor.rgb, float3(0.299, 0.587, 0.114));
                    frontColor.rgb = float3(fLum, fLum, fLum);
                    
                    float bLum = dot(backColor.rgb, float3(0.299, 0.587, 0.114));
                    backColor.rgb = float3(bLum, bLum, bLum);
                }

                // 👉 카메라-원점 거리 기반 채도 보정
                if (_UseDistanceDesaturation > 0.5)
                {
                    float3 camToOrigin = _CameraWorldPos.xyz - _OriginWorldPos.xyz;
                    float dist = length(camToOrigin);
                    float saturation = saturate(1.0 - dist * 0.1); // 거리 10 이상이면 거의 무채색

                    frontColor.rgb = lerp(dot(frontColor.rgb, float3(0.299, 0.587, 0.114)).xxx, frontColor.rgb, saturation);
                    backColor.rgb = lerp(dot(backColor.rgb, float3(0.299, 0.587, 0.114)).xxx, backColor.rgb, saturation);
                }

                if (validFront && !validBack)
                    return frontColor * _Opacity;
                else if (!validFront && validBack)
                    return backColor * _Opacity;
                else if (!validFront && !validBack)
                    discard;

                float frontWeight = 1.0 - saturate(frontR * _Scale);
                float backWeight = 1.0 - saturate(backR * _Scale);
                float total = frontWeight + backWeight;
                float blend = (total > 0.0) ? (backWeight / total) : 0.5;

                fixed4 col = lerp(frontColor, backColor, blend);
                col.a *= _Opacity;
                return col;
            }

            ENDCG
        }
    }
    FallBack "Diffuse"
}
